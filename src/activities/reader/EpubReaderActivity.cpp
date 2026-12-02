#include "EpubReaderActivity.h"

#include "TaskCores.h"
#if CROSSDINK_SCALABLE_FONTS
#include <HalScalableFont.h>
#include <Knobs.h>
#endif
#include <Arduino.h>
#include <BidiUtils.h>
#include <BookKey.h>
#include <Epub/Page.h>
#include <Epub/PageCountEstimator.h>
#include <Epub/SpineSizeLookup.h>
#include <Epub/blocks/TextBlock.h>
#include <Epub/converters/DirectPixelWriter.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <MemoryBudget.h>
#include <PerfLog.h>
#include <PersistableStore.h>
#include <Utf8.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>

#include "../settings/DictionarySelectActivity.h"
#include "../settings/KOReaderSettingsActivity.h"
#include "BookStatsActivity.h"
#include "BookStatsTracking.h"
#include "ClipSelectionActivity.h"
#include "ClippingStore.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "DictionaryWordSelectActivity.h"
#include "EpubGrayscale.h"
#include "EpubReaderBookmarkListActivity.h"
#include "EpubReaderChapterSelectionActivity.h"
#include "EpubReaderClippingListActivity.h"
#include "EpubReaderDrawerActivity.h"
#include "EpubReaderFootnoteSelectActivity.h"
#include "EpubReaderFootnotesActivity.h"
#include "EpubReaderPercentSelectionActivity.h"
#include "EpubReaderUtils.h"
#include "FocusReadingText.h"
#include "GlobalActions.h"
#include "HeldWrites.h"
#include "KOReaderCredentialStore.h"
#include "KOReaderSyncActivity.h"
#include "KOSyncAuto.h"
#include "LookedUpWordsActivity.h"
#include "MappedInputManager.h"
#include "NearbyBookPositionSyncActivity.h"
#include "PageWordGeometry.h"
#include "ProgressMapper.h"
#include "PublisherFontSystem.h"
#include "QrDisplayActivity.h"
#include "QuickActions.h"
#include "ReaderExitSave.h"
#include "ReaderFontLoading.h"
#include "ReaderProgressShadow.h"
#include "ReaderUtils.h"
#include "ReadingPace.h"
#include "ReadingSessionStats.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "SilentRestart.h"
#include "TtfRenderProfileStore.h"
#include "WordRef.h"
#include "activities/home/RecentBookProgress.h"
#include "activities/reader/ControlsOptionsActivity.h"
#include "activities/settings/StatusBarSettingsActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/IntervalSelectionActivity.h"
#include "clippings/ClippingHighlightGeometry.h"
#include "clippings/ClippingMatchTracker.h"
#include "clippings/ClippingTextMatcher.h"
#include "clippings/ClippingsManager.h"
#include "components/HomeCoverThumbs.h"
#include "components/UITheme.h"
#include "platform/InputTask.h"
#if CROSSDINK_APP_CAP_TOUCH
#include "components/TouchHeaderBackButton.h"
#endif
#include "fontIds.h"
#include "sync/BookSyncFile.h"
#include "sync/SyncPending.h"
#include "util/BookCacheUtils.h"
#include "util/BookMoveUtils.h"
#include "util/Dictionary.h"
#include "util/DictionaryRegistry.h"
#include "util/ScreenshotUtil.h"

#ifndef SIMULATOR
#include <freertos/idf_additions.h>
#endif

namespace {
// DrawAhead stacks (24 KB) live in PSRAM, so opening a book
// never needs a large internal block for them. Only jobs that never write
// flash may use one (these touch the SD card only). The worker parks after
// giving its done semaphore; the joiner deletes it, which frees the stack.
bool startPsramWorker(TaskFunction_t fn, const char* name, const uint32_t stackBytes, void* arg, TaskHandle_t* task,
                      const BaseType_t core = TaskCores::kWorker, const UBaseType_t priority = 1) {
#ifdef SIMULATOR
  return xTaskCreatePinnedToCore(fn, name, stackBytes, arg, priority, task, core) == pdPASS;
#else
  return xTaskCreatePinnedToCoreWithCaps(fn, name, stackBytes, arg, priority, task, core,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
#endif
}

[[noreturn]] void parkPsramWorker() {
#ifdef SIMULATOR
  vTaskDelete(nullptr);
#endif
  for (;;) vTaskSuspend(nullptr);
}

void deletePsramWorker(TaskHandle_t task) {
#ifndef SIMULATOR
  vTaskDeleteWithCaps(task);
#else
  (void)task;
#endif
}

KNOB_ALIAS(TOUCH_DICTIONARY_LOOKUP_HOLD_MS, dictHoldMs);  // Goodies > Knobs
// pagesPerRefresh now comes from SETTINGS.getRefreshFrequency()
KNOB_ALIAS(longPressMenuMs, menuHoldMs);  // Goodies > Knobs
constexpr uint16_t DEFAULT_AUTO_PAGE_TURN_INTERVAL_S = 30;
constexpr uint16_t MIN_AUTO_PAGE_TURN_INTERVAL_S = 5;
constexpr uint16_t MAX_AUTO_PAGE_TURN_INTERVAL_S = 120;
KNOB_ALIAS(MAX_PAGE_LOAD_RETRIES, pageLoadRetries);  // Goodies > Knobs
constexpr uint8_t LEGACY_READER_SETTINGS_FILE_VERSION = 1;
constexpr uint8_t PRE_WORD_SPACING_READER_SETTINGS_FILE_VERSION = 2;
constexpr uint8_t PRE_INDEXING_METHOD_READER_SETTINGS_FILE_VERSION = 3;
constexpr uint8_t PRE_DICTIONARY_FONT_READER_SETTINGS_FILE_VERSION = 4;
constexpr uint8_t PRE_POINT_SIZE_READER_SETTINGS_FILE_VERSION = 5;
constexpr uint8_t PRE_DICTIONARY_FONT_SIZE_READER_SETTINGS_FILE_VERSION = 6;
constexpr uint8_t PRE_SPLIT_SCREEN_MARGIN_READER_SETTINGS_FILE_VERSION = 7;
constexpr uint8_t PRE_GLOBAL_DARK_MODE_READER_SETTINGS_FILE_VERSION = 8;
constexpr uint8_t PRE_FIELD_OVERRIDES_READER_SETTINGS_FILE_VERSION = 9;
constexpr uint8_t PRE_CHARACTER_SPACING_READER_SETTINGS_FILE_VERSION = 10;
// Versions 12 and 13 match CrossInk's byte layouts, so reader settings carried over
// from a CrossInk card load cleanly. CrossInk's v11 has no CrossDink twin and stays rejected.
constexpr uint8_t PRE_PUBLISHER_FONTS_READER_SETTINGS_FILE_VERSION = 12;
constexpr uint8_t READER_SETTINGS_FILE_VERSION = 13;
// Value of the reserved former indexing method byte, kept so older firmware reads it as IncreMENTAL.
constexpr uint8_t INDEXING_METHOD_INCREMENTAL_MENTAL = 2;
constexpr uint8_t READER_SETTINGS_FLAG_CUSTOM = 1 << 0;
constexpr uint8_t READER_SETTINGS_FLAG_AUTO_PAGE_TURN = 1 << 1;
constexpr uint8_t READER_SETTINGS_FLAG_RENDER_MODE = 1 << 2;
constexpr uint8_t READER_SETTINGS_FLAG_DICTIONARY_FONT = 1 << 3;
constexpr uint8_t READER_SETTINGS_FLAG_SAFE_MODE = 1 << 4;
constexpr char READER_SETTINGS_FILE_NAME[] = "/reader_settings.bin";
// The current record is 160 B; older versions are shorter.
constexpr size_t READER_SETTINGS_MAX_BYTES = 192;
KNOB_ALIAS(MIN_MANUAL_PAGE_TURN_GAP_MS, pageTurnGapMs);         // Goodies > Knobs
KNOB_ALIAS(IDLE_SD_FONT_PREWARM_DELAY_MS, fontPrewarmDelayMs);  // Goodies > Knobs, as the two below
KNOB_ALIAS(IDLE_SD_FONT_PREWARM_MIN_FREE, idlePrewarmMinFree);
KNOB_ALIAS(IDLE_SD_FONT_PREWARM_MIN_MAX_ALLOC, idlePrewarmMinBlock);
constexpr unsigned long MIN_READING_STATS_PAGE_MS = 2000UL;
constexpr uint32_t MIN_READING_PACE_SAMPLE_SECONDS = 2;
constexpr uint16_t FOOTNOTE_PREVIEW_MAX_PAGES = 3;
#if CROSSDINK_APP_CAP_TOUCH
constexpr int TOUCH_FOOTNOTE_TARGET_SIZE = 48;
#endif
constexpr uint8_t PUBLISHER_PAGE_NUMBER_LEFT_MARGIN_MIN = 15;
constexpr int PUBLISHER_PAGE_NUMBER_X = 5;
constexpr uint16_t CLIP_ADVANCE_CODEPOINT_CAPACITY = 256;

int publisherPageNumberX(const GfxRenderer& renderer) {
#if (defined(FREEINK_DEVICE_X4PRO) && FREEINK_DEVICE_X4PRO) || \
    (defined(FREEINK_DEVICE_X4CLASSIC) && FREEINK_DEVICE_X4CLASSIC)
  if (renderer.getOrientation() == GfxRenderer::Orientation::LandscapeCounterClockwise) {
    return PUBLISHER_PAGE_NUMBER_X + 5;
  }
#endif

  return PUBLISHER_PAGE_NUMBER_X;
}

struct ClipAdvanceCollector {
  static constexpr uint8_t STYLE_COUNT = 4;
  uint32_t codepoints[STYLE_COUNT][CLIP_ADVANCE_CODEPOINT_CAPACITY]{};
  uint16_t counts[STYLE_COUNT]{};
  uint8_t truncatedStyles = 0;
  std::string rtlTokenScratch;
  std::string rtlVisualScratch;

  void reset() {
    std::fill(std::begin(counts), std::end(counts), 0);
    truncatedStyles = 0;
    rtlTokenScratch.clear();
    rtlVisualScratch.clear();
  }

  bool addCodepoint(const uint8_t style, const uint32_t codepoint) {
    auto& count = counts[style];
    auto* bucket = codepoints[style];
    if (std::find(bucket, bucket + count, codepoint) != bucket + count) return false;
    if (count >= CLIP_ADVANCE_CODEPOINT_CAPACITY) {
      truncatedStyles |= static_cast<uint8_t>(1U << style);
      return true;
    }
    bucket[count++] = codepoint;
    return false;
  }

  bool addLogicalText(const uint8_t style, const char* text) {
    const auto* p = reinterpret_cast<const unsigned char*>(text);
    uint32_t codepoint = 0;
    while ((codepoint = utf8NextCodepoint(&p))) {
      if (addCodepoint(style, codepoint)) return true;
    }
    return false;
  }
};

uint32_t pagesCentipages(const float pages) {
  if (pages <= 0.0f) {
    return 0;
  }
  if (pages >= static_cast<float>(UINT32_MAX) / 100.0f) {
    return UINT32_MAX;
  }
  return static_cast<uint32_t>(pages * 100.0f + 0.5f);
}

std::string confirmationHeading(const StrId actionLabelId) {
  return std::string(tr(STR_CONFIRM)) + ": " + std::string(I18N.get(actionLabelId));
}

EpubRenderMode normalizeRenderMode(const uint8_t rawMode) {
  return isValidEpubRenderMode(rawMode) ? static_cast<EpubRenderMode>(rawMode) : EpubRenderMode::CrossDinkDefault;
}

uint8_t normalizeRenderModeRaw(const uint8_t rawMode) { return static_cast<uint8_t>(normalizeRenderMode(rawMode)); }

void getSyncPageAnchors(const Section& section, const int page, std::optional<uint16_t>& paragraphIndex,
                        std::optional<uint16_t>& listItemIndex) {
  if (page < 0 || page >= section.pageCount) {
    return;
  }

  const uint16_t sourcePage = static_cast<uint16_t>(page);
  if (const auto pIdx = section.getParagraphIndexForPage(sourcePage)) {
    paragraphIndex = *pIdx;
  }
  if (const auto liIdx = section.getListItemIndexForPage(sourcePage); liIdx.has_value() && *liIdx > 0) {
    listItemIndex = *liIdx;
  }
}

uint64_t hashFootnotePreviewAnchor(const std::string& anchor) {
  uint64_t hash = 1469598103934665603ULL;
  for (const char c : anchor) {
    hash ^= static_cast<uint8_t>(c);
    hash *= 1099511628211ULL;
  }
  return hash;
}

const char* labelForRenderModeToast(const EpubRenderMode renderMode) {
  switch (renderMode) {
    case EpubRenderMode::Balanced:
      return tr(STR_BALANCED_MODE);
    case EpubRenderMode::Light:
      return tr(STR_LIGHT_MODE);
    case EpubRenderMode::CrossDinkDefault:
    default:
      return "";
  }
}

std::array<EpubRenderMode, 3> fallbackModesForSelection(const EpubRenderMode selectedMode, uint8_t& count) {
  switch (selectedMode) {
    case EpubRenderMode::Balanced:
      count = 2;
      return {EpubRenderMode::Balanced, EpubRenderMode::Light, EpubRenderMode::Light};
    case EpubRenderMode::Light:
      count = 1;
      return {EpubRenderMode::Light, EpubRenderMode::Light, EpubRenderMode::Light};
    case EpubRenderMode::CrossDinkDefault:
    default:
      count = 3;
      return {EpubRenderMode::CrossDinkDefault, EpubRenderMode::Balanced, EpubRenderMode::Light};
  }
}

struct SectionBuildProfile {
  EpubRenderMode renderMode;
  bool embeddedStyle;
  bool focusReadingEnabled;
  bool guideReadingEnabled;
  const char* label;
  bool safeMode;
};

const char* sectionBuildLabelForRenderMode(const EpubRenderMode renderMode) {
  switch (renderMode) {
    case EpubRenderMode::Balanced:
      return "balanced";
    case EpubRenderMode::Light:
      return "light";
    case EpubRenderMode::CrossDinkDefault:
    default:
      return "primary";
  }
}

SectionBuildProfile buildProfileForRenderMode(const EpubRenderMode renderMode) {
  return SectionBuildProfile{renderMode,
                             SETTINGS.embeddedStyle != 0,
                             SETTINGS.focusReadingEnabled != 0,
                             SETTINGS.guideReadingEnabled != 0,
                             sectionBuildLabelForRenderMode(renderMode),
                             false};
}

bool shouldAttemptSafeModeFallback() {
  return SETTINGS.embeddedStyle != 0 || SETTINGS.focusReadingEnabled != 0 || SETTINGS.guideReadingEnabled != 0;
}

SectionBuildProfile safeModeBuildProfile() {
  return SectionBuildProfile{EpubRenderMode::Light, false, false, false, "safe", true};
}

struct SectionBuildAttempt {
  bool succeeded;
  bool lowMemory;
};

struct SectionFallbackResult {
  bool succeeded = false;
  bool lastAttemptLowMemory = false;
  bool usedSafeMode = false;
};

template <typename BuildFn, typename BeforeRetryFn>
SectionFallbackResult runSectionBuildFallbacks(const EpubRenderMode selectedMode, const bool allowSafeMode,
                                               BuildFn& build, BeforeRetryFn& beforeRetry,
                                               const SectionBuildAttempt* initialAttempt = nullptr) {
  SectionFallbackResult result;
  uint8_t fallbackCount = 0;
  const auto fallbackModes = fallbackModesForSelection(selectedMode, fallbackCount);
  uint8_t firstModeIndex = 0;
  if (initialAttempt) {
    result.succeeded = initialAttempt->succeeded;
    result.lastAttemptLowMemory = initialAttempt->lowMemory;
    firstModeIndex = 1;
  }
  for (uint8_t i = firstModeIndex; i < fallbackCount && !result.succeeded; ++i) {
    const SectionBuildProfile profile = buildProfileForRenderMode(fallbackModes[i]);
    if (i > 0) {
      if (!result.lastAttemptLowMemory) break;
      beforeRetry(profile);
    }
    const SectionBuildAttempt attempt = build(profile);
    result.succeeded = attempt.succeeded;
    result.lastAttemptLowMemory = attempt.lowMemory;
  }

  if (!result.succeeded && result.lastAttemptLowMemory && allowSafeMode) {
    const SectionBuildProfile profile = safeModeBuildProfile();
    beforeRetry(profile);
    const SectionBuildAttempt attempt = build(profile);
    result.succeeded = attempt.succeeded;
    result.lastAttemptLowMemory = attempt.lowMemory;
    result.usedSafeMode = attempt.succeeded;
  }
  return result;
}

ReaderRenderSpec readerRenderSpecForProfile(const int fontId, const uint16_t viewportWidth,
                                            const uint16_t viewportHeight, const SectionBuildProfile& profile) {
  ReaderRenderSpec spec = SETTINGS.readerRenderSpec(viewportWidth, viewportHeight, profile.renderMode);
  spec.fontId = fontId;
  spec.embeddedStyle = profile.embeddedStyle;
  if (!spec.embeddedStyle) spec.publisherFonts = PublisherFonts::Off;
#if CROSSDINK_SCALABLE_FONTS
  if (spec.publisherFonts != PublisherFonts::Off) spec.publisherFontSignature = bookFontSystem.signature();
  // A book without embedded faces lays out as with the setting off: no body-font scan, same section cache.
  if (!spec.publisherFontSignature) spec.publisherFonts = PublisherFonts::Off;
#endif
  spec.focusReadingEnabled = profile.focusReadingEnabled;
  spec.guideReadingEnabled = profile.guideReadingEnabled;
  return spec;
}

void ensureReaderSdFontLoaded(GfxRenderer& renderer, Epub* epub) {
  if (epub && SETTINGS.embeddedStyle && !epub->ensureCssCache()) {
    LOG_ERR("READER", "Could not prepare requested embedded styles");
  }
  const auto* css = epub ? epub->getCssParser() : nullptr;
  const bool useCssSizes =
      SETTINGS.embeddedStyle && normalizeRenderMode(SETTINGS.epubRenderMode) != EpubRenderMode::Light;
  sdFontSystem.setContentSizeScales(css && useCssSizes && SETTINGS.sdFontFamilyName[0]
                                        ? css->contentFontSizeScales()
                                        : std::array<uint16_t, 2>{512, 192});
  sdFontSystem.ensureLoaded(renderer);
  // S3 scalable faces are already kept in PSRAM. Keep their small catalog while
  // reading too, so opening Font Size does not rescan the SD card. Bitmap/C3
  // paths retain the previous heap-headroom behavior.
#if CROSSDINK_SCALABLE_FONTS
  if (sdFontSystem.hasResidentScalableFamily(SETTINGS.sdFontFamilyName)) return;
#endif
  sdFontSystem.releaseRegistry();
}

void applySafeModeReaderSettings() {
  SETTINGS.epubRenderMode = static_cast<uint8_t>(EpubRenderMode::Light);
  SETTINGS.embeddedStyle = 0;
  SETTINGS.focusReadingEnabled = 0;
  SETTINGS.guideReadingEnabled = 0;
}

bool hasEmSpacePrefix(const char* text) {
  return text && static_cast<unsigned char>(text[0]) == 0xE2 && static_cast<unsigned char>(text[1]) == 0x80 &&
         static_cast<unsigned char>(text[2]) == 0x83;
}

bool hasEmSpacePrefix(const std::string& text) { return text.size() >= 3 && hasEmSpacePrefix(text.c_str()); }

bool hasVisibleWordText(const char* text) {
  const char* cursor = text + (hasEmSpacePrefix(text) ? 3 : 0);
  while (*cursor) {
    if (*cursor != ' ' && *cursor != '\t' && *cursor != '\r' && *cursor != '\n') return true;
    cursor++;
  }
  return false;
}

bool hasVisibleWordText(const std::string& text) { return hasVisibleWordText(text.c_str()); }

struct ClippingPageMatch {
  uint32_t sourceStart = UINT32_MAX;
  uint32_t sourceEnd = UINT32_MAX;
  uint16_t startWord = 0;
  uint16_t endWord = 0;
  uint16_t tableSelection = UINT16_MAX;
  bool startsAtClipStart = false;
  bool reachesClipEnd = false;
};

bool isUtf8SpaceAt(const char* cursor, size_t& advance) {
  const auto c = static_cast<unsigned char>(cursor[0]);
  if (c == 0xC2 && cursor[1] != '\0' && static_cast<unsigned char>(cursor[1]) == 0xA0) {
    advance = 2;
    return true;
  }
  if (c == 0xE2 && cursor[1] != '\0' && cursor[2] != '\0' && static_cast<unsigned char>(cursor[1]) == 0x80) {
    const auto c2 = static_cast<unsigned char>(cursor[2]);
    if (c2 == 0x83 || c2 == 0xAF) {
      advance = 3;
      return true;
    }
  }
  return false;
}

bool nextClipToken(const char*& cursor, const char*& tokenStart, size_t& tokenLen) {
  while (*cursor != '\0') {
    size_t advance = 0;
    if (std::isspace(static_cast<unsigned char>(*cursor)) || isUtf8SpaceAt(cursor, advance)) {
      cursor += advance > 0 ? advance : 1;
      continue;
    }
    break;
  }
  if (*cursor == '\0') {
    tokenStart = nullptr;
    tokenLen = 0;
    return false;
  }

  tokenStart = cursor;
  while (*cursor != '\0') {
    size_t advance = 0;
    if (std::isspace(static_cast<unsigned char>(*cursor)) || isUtf8SpaceAt(cursor, advance)) {
      break;
    }
    cursor++;
  }
  tokenLen = static_cast<size_t>(cursor - tokenStart);
  return true;
}

uint16_t countClipTokens(const std::string& text) {
  uint16_t count = 0;
  const char* cursor = text.c_str();
  const char* token = nullptr;
  size_t len = 0;
  while (nextClipToken(cursor, token, len) && count < UINT16_MAX) {
    count++;
  }
  return count;
}

bool advanceClipCursorToToken(const std::string& text, const uint16_t targetIndex, const char*& cursor,
                              const char*& tokenStart, size_t& tokenLen) {
  cursor = text.c_str();
  uint16_t index = 0;
  while (nextClipToken(cursor, tokenStart, tokenLen)) {
    if (index == targetIndex) {
      return true;
    }
    index++;
  }
  tokenStart = nullptr;
  tokenLen = 0;
  return false;
}

ClippingTextMatcher::TokenFragmentResult matchPageWordToToken(const TextBlock& block, const uint16_t wordIndex,
                                                              const char* token, const size_t tokenLen,
                                                              const size_t tokenOffset = 0) {
  const char* word = block.wordText(wordIndex);
  const char* visibleWord = word + (hasEmSpacePrefix(word) ? 3 : 0);
  return ClippingTextMatcher::matchTokenFragmentWithLength(visibleWord, block.wordEndsWithInsertedHyphen(wordIndex),
                                                           token, tokenLen, tokenOffset);
}

template <typename Pages, typename Callback>
bool forEachPageTextLine(const Pages& page, Callback&& callback) {
  using CallbackType = std::remove_reference_t<Callback>;
  return page.forEachTextLine(
      [](const PageTextLine& line, void* context) { return (*static_cast<CallbackType*>(context))(line); }, &callback);
}

template <typename Pages, typename Callback>
bool forEachVisiblePageWord(const Pages& page, Callback&& callback) {
  uint16_t wordIndex = 0;
  return forEachPageTextLine(page, [&](const PageTextLine& line) {
    const auto& block = *line.block;
    const uint16_t count = block.wordCount();
    for (uint16_t i = 0; i < count; ++i) {
      const char* word = block.wordText(i);
      const char* visibleWord = word + (hasEmSpacePrefix(word) ? 3 : 0);
      bool hasVisibleText = false;
      for (const char* p = visibleWord; *p != '\0'; ++p) {
        if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
          hasVisibleText = true;
          break;
        }
      }
      if (!hasVisibleText) continue;

      if (!callback(wordIndex, line, block, i)) {
        return false;
      }
      wordIndex++;
    }
    return true;
  });
}

template <typename Pages>
bool matchClipRunFromPageWord(const Pages& page, const std::string& clippingText, const uint16_t startPageWord,
                              const uint16_t startClipToken, const uint16_t minPartialMatch,
                              const uint8_t expectedTableColumn, ClippingPageMatch& match,
                              const bool allowShortBoundary = false) {
  const char* cursor = nullptr;
  const char* token = nullptr;
  size_t tokenLen = 0;
  if (!advanceClipCursorToToken(clippingText, startClipToken, cursor, token, tokenLen)) {
    return false;
  }

  uint16_t matchedTokens = 0;
  uint16_t lastWord = startPageWord;
  size_t tokenOffset = 0;
  bool reachedClipEnd = false;
  bool stoppedByMismatch = false;
  uint16_t tableSelection = UINT16_MAX;
  const bool tableColumnOnly = expectedTableColumn != UINT8_MAX;

  forEachVisiblePageWord(
      page, [&](const uint16_t wordIndex, const PageTextLine& line, const TextBlock& block, const size_t i) {
        if (wordIndex < startPageWord) {
          return true;
        }
        if (tableColumnOnly && wordIndex == startPageWord) {
          tableSelection = line.tableSelection;
          if (!ClippingHighlightGeometry::matchesTableColumn(
                  expectedTableColumn, static_cast<uint8_t>(tableSelection % TableFragmentRow::MAX_SERIALIZED_CELLS),
                  TableFragmentRow::MAX_SERIALIZED_CELLS)) {
            return false;
          }
        }
        if (tableColumnOnly && !ClippingHighlightGeometry::matchesTableSelection(tableSelection, line.tableSelection)) {
          return true;
        }

        const auto fragmentResult = matchPageWordToToken(block, static_cast<uint16_t>(i), token, tokenLen, tokenOffset);
        if (fragmentResult.match == ClippingTextMatcher::TokenFragmentMatch::MISMATCH) {
          stoppedByMismatch = true;
          return false;
        }

        lastWord = wordIndex;
        if (fragmentResult.match == ClippingTextMatcher::TokenFragmentMatch::CONTINUES_TOKEN) {
          tokenOffset += fragmentResult.tokenBytes;
          return true;
        }

        matchedTokens++;
        tokenOffset = 0;
        if (!nextClipToken(cursor, token, tokenLen)) {
          reachedClipEnd = true;
          return false;
        }
        return true;
      });

  if (matchedTokens == 0) {
    return false;
  }

  if (stoppedByMismatch) {
    return false;
  }

  if (!ClippingTextMatcher::isReliableRun(startClipToken, reachedClipEnd, matchedTokens, minPartialMatch) &&
      !(allowShortBoundary && (startClipToken == 0 || startPageWord == 0))) {
    return false;
  }

  match.startWord = startPageWord;
  match.endWord = lastWord;
  match.tableSelection = tableSelection;
  match.startsAtClipStart = startClipToken == 0;
  match.reachesClipEnd = reachedClipEnd;
  return true;
}

template <typename Pages>
bool findClippingTextInPages(const Pages& page, const std::string& clippingText, ClippingPageMatch& match,
                             bool* uniqueMatch = nullptr, const uint8_t expectedTableColumn = UINT8_MAX,
                             const bool allowShortBoundary = false, const uint16_t requiredBoundary = UINT16_MAX) {
  if (clippingText.empty()) return false;

  const uint16_t tokenCount = countClipTokens(clippingText);
  if (tokenCount == 0) return false;
  const uint16_t minPartialMatch = std::min<uint16_t>(tokenCount, 3);
  const bool tableColumnOnly = expectedTableColumn != UINT8_MAX;

  ClippingMatchTracker matches;

  forEachVisiblePageWord(
      page, [&](const uint16_t wordIndex, const PageTextLine& line, const TextBlock& block, const size_t i) {
        if (tableColumnOnly && (!ClippingHighlightGeometry::isTableColumnCandidate(line.tableSelection) ||
                                line.tableSelection % TableFragmentRow::MAX_SERIALIZED_CELLS != expectedTableColumn)) {
          return true;
        }
        const char* cursor = clippingText.c_str();
        const char* token = nullptr;
        size_t tokenLen = 0;
        uint16_t tokenIndex = 0;
        while (nextClipToken(cursor, token, tokenLen)) {
          if (tokenIndex >= tokenCount) {
            break;
          }
          ClippingPageMatch candidate;
          if (matchPageWordToToken(block, static_cast<uint16_t>(i), token, tokenLen).match !=
                  ClippingTextMatcher::TokenFragmentMatch::MISMATCH &&
              matchClipRunFromPageWord(page, clippingText, wordIndex, tokenIndex, minPartialMatch, expectedTableColumn,
                                       candidate, allowShortBoundary) &&
              (requiredBoundary == UINT16_MAX ||
               (candidate.startWord < requiredBoundary && candidate.endWord >= requiredBoundary))) {
            if (matches.record(candidate.startWord, candidate.endWord)) {
              match = candidate;
            }
            if (!uniqueMatch || !matches.unique()) {
              return false;
            }
          }
          tokenIndex++;
        }
        return true;
      });

  if (uniqueMatch) {
    *uniqueMatch = matches.unique();
  }
  return matches.found();
}

uint16_t countVisiblePageWords(const Page& page) {
  uint16_t count = 0;
  forEachVisiblePageWord(page, [&](const uint16_t, const PageTextLine&, const TextBlock&, const size_t) {
    if (count == UINT16_MAX) return false;
    count++;
    return true;
  });
  return count;
}

// A view over two already-loaded pages; words are visited without copying text.
struct AdjacentClippingPages {
  const Page& first;
  const Page& second;

  bool forEachTextLine(bool (*callback)(const PageTextLine&, void*), void* context) const {
    return first.forEachTextLine(callback, context) && second.forEachTextLine(callback, context);
  }
};

bool findClippingTextOnPage(Section& section, const Page& page, const std::string& clippingText,
                            ClippingPageMatch& match, bool* uniqueMatch = nullptr,
                            const uint8_t expectedTableColumn = UINT8_MAX) {
  if (findClippingTextInPages(page, clippingText, match, uniqueMatch, expectedTableColumn)) return true;

  // Only read a neighbor if this page has an otherwise plausible short fragment.
  // A coincidental trailing "and" must agree with text across the page break.
  ClippingPageMatch shortMatch;
  if (!findClippingTextInPages(page, clippingText, shortMatch, nullptr, expectedTableColumn, true)) return false;

  const uint16_t currentWordCount = countVisiblePageWords(page);
  if (currentWordCount == 0) return false;
  for (const int direction : {1, -1}) {
    const int neighborIndex = section.currentPage + direction;
    if (neighborIndex < 0 || neighborIndex >= section.pageCount) continue;
    // Keep at most one temporary neighboring page, and release it on each attempt.
    // loadPage scopes its reader or reuses the build handle; currentPage is unchanged.
    auto neighbor = section.loadPage(neighborIndex);
    if (!neighbor) {
      LOG_ERR("CLIP", "Could not verify clipping across page %d", neighborIndex);
      continue;
    }
    const bool nextPage = direction > 0;
    const uint16_t boundary = nextPage ? currentWordCount : countVisiblePageWords(*neighbor);
    if (boundary == 0) continue;
    const AdjacentClippingPages pages{nextPage ? page : *neighbor, nextPage ? *neighbor : page};
    if (!findClippingTextInPages(pages, clippingText, match, uniqueMatch, expectedTableColumn, false, boundary)) {
      continue;
    }
    if (nextPage) {
      match.endWord = currentWordCount - 1;
      match.reachesClipEnd = false;
    } else {
      match.startWord = 0;
      match.endWord -= boundary;
      match.startsAtClipStart = false;
    }
    return true;
  }
  return false;
}

bool findClippingStoredRangeOnPage(const Page& page, const Clipping& clipping, const uint16_t currentPage,
                                   const uint16_t currentPageCount, ClippingPageMatch& match) {
  if (clipping.wordCount == 0 || clipping.pageCount == 0 || currentPageCount == 0 || currentPage >= currentPageCount) {
    return false;
  }
  if (clipping.startPage > clipping.endPage || currentPage < clipping.startPage || currentPage > clipping.endPage) {
    return false;
  }

  const uint16_t pageWordCount = countVisiblePageWords(page);
  if (pageWordCount == 0) return false;

  uint16_t startWord = 0;
  uint16_t endWord = static_cast<uint16_t>(pageWordCount - 1);
  if (currentPage == clipping.startPage) {
    if (clipping.startWordIndex >= pageWordCount) return false;
    startWord = clipping.startWordIndex;
  }
  if (currentPage == clipping.endPage) {
    if (clipping.endWordIndex >= pageWordCount) return false;
    endWord = clipping.endWordIndex;
  }
  if (startWord > endWord) return false;

  match.startWord = startWord;
  match.endWord = endWord;
  match.tableSelection = clipping.tableSelection;
  return true;
}

bool findClippingSourceRangeOnPage(const Page& page, const Clipping& clipping, ClippingPageMatch& match) {
  if (!clippingHasSourceRange(clipping)) return false;
  bool found = false;
  forEachVisiblePageWord(page, [&](const uint16_t, const PageTextLine&, const TextBlock& block, const size_t i) {
    const auto source = block.wordSourceRange(i);
    found = source.valid() && source.start < clipping.sourceEnd && source.end > clipping.sourceStart;
    return !found;
  });
  if (found) {
    match.sourceStart = clipping.sourceStart;
    match.sourceEnd = clipping.sourceEnd;
  }
  return found;
}

void cacheClippingSourceRangeOnPage(const Page& page, const size_t index, const Clipping& clipping,
                                    const uint16_t currentPage, const ClippingPageMatch& match) {
  if (clippingHasSourceRange(clipping) || clippingSourceRangeBlocked(clipping) ||
      (currentPage != clipping.startPage && currentPage != clipping.endPage))
    return;
  uint32_t start = UINT32_MAX, end = 0;
  bool complete = true;
  std::string_view prefix, suffix;
  forEachVisiblePageWord(
      page, [&](const uint16_t word, const PageTextLine& line, const TextBlock& block, const size_t i) {
        if (word < match.startWord || word > match.endWord ||
            !ClippingHighlightGeometry::matchesTableSelection(match.tableSelection, line.tableSelection))
          return true;
        const auto source = block.wordSourceRange(i);
        if (source.known() && !source.valid()) return true;
        if (!source.valid()) {
          complete = false;
          return false;
        }
        const char* text = block.wordText(i);
        size_t length = block.wordTextLen(i);
        if (hasEmSpacePrefix(text)) {
          text += 3;
          length -= 3;
        }
        if (block.wordEndsWithInsertedHyphen(i) && length && text[length - 1] == '-') --length;
        if (source.start < start) {
          start = source.start;
          prefix = std::string_view(text, length);
        }
        if (source.end > end) {
          end = source.end;
          suffix = std::string_view(text, length);
        }
        return true;
      });
  if (complete && start < end) {
    bool edgesMatch = false;
    if (!CLIPPINGS.clippingTextMatchesEdges(clipping, currentPage == clipping.startPage ? prefix : std::string_view{},
                                            currentPage == clipping.endPage ? suffix : std::string_view{}, edgesMatch))
      return;
    if (!edgesMatch) {
      CLIPPINGS.cacheSourceRange(index, UINT32_MAX, 0);
      return;
    }
    CLIPPINGS.cacheSourceRange(index, currentPage == clipping.startPage ? start : UINT32_MAX,
                               currentPage == clipping.endPage ? end : UINT32_MAX);
  }
}

uint16_t clampSectionPage(const uint32_t page, const uint16_t pageCount) {
  if (pageCount == 0) return 0;
  return static_cast<uint16_t>(std::min<uint32_t>(page, pageCount - 1));
}

uint16_t pageFromStoredProgress(const float progress, const uint16_t pageCount) {
  if (pageCount == 0 || progress <= 0.0f) return 0;
  if (progress >= 1.0f) return static_cast<uint16_t>(pageCount - 1);
  return clampSectionPage(static_cast<uint32_t>(progress * static_cast<float>(pageCount) + 0.001f), pageCount);
}

uint16_t approximateRelayoutPage(const Clipping& clipping, const uint16_t currentPageCount) {
  if (currentPageCount == 0) return 0;
  if (clipping.pageCount <= 1) return 0;

  const uint32_t oldLastPage = static_cast<uint32_t>(clipping.pageCount - 1);
  const uint32_t newLastPage = static_cast<uint32_t>(currentPageCount - 1);
  const uint32_t scaledPage =
      (static_cast<uint32_t>(clipping.startPage) * newLastPage + oldLastPage / 2U) / oldLastPage;
  return clampSectionPage(scaledPage, currentPageCount);
}

uint16_t resolveParagraphJumpPage(const Section& section, const uint16_t paragraphIndex, const uint16_t fallbackPage) {
  if (section.pageCount == 0 || paragraphIndex == UINT16_MAX) return fallbackPage;

  const uint16_t pageCount = static_cast<uint16_t>(section.pageCount);
  const uint16_t clampedFallback = clampSectionPage(fallbackPage, pageCount);
  const auto paragraphPage = section.getPageForParagraphIndex(paragraphIndex);
  if (!paragraphPage.has_value()) return clampedFallback;

  const uint16_t startPage = clampSectionPage(*paragraphPage, pageCount);
  if (clampedFallback < startPage) return startPage;

  if (paragraphIndex < UINT16_MAX - 1) {
    const auto nextParagraphPage = section.getPageForParagraphIndex(static_cast<uint16_t>(paragraphIndex + 1));
    if (nextParagraphPage.has_value() && *nextParagraphPage > startPage && clampedFallback >= *nextParagraphPage) {
      return static_cast<uint16_t>(*nextParagraphPage - 1);
    }
  }

  return clampedFallback;
}

uint8_t tableColumnForSelection(const uint16_t tableSelection) {
  return tableSelection == UINT16_MAX ? UINT8_MAX
                                      : static_cast<uint8_t>(tableSelection % TableFragmentRow::MAX_SERIALIZED_CELLS);
}

bool pageContainsClippingText(Section& section, const std::string& clippingText, const uint16_t page,
                              const uint8_t expectedTableColumn = UINT8_MAX) {
  section.currentPage = page;
  auto loadedPage = section.loadPage(page);
  if (!loadedPage) return false;

  ClippingPageMatch match;
  return findClippingTextOnPage(section, *loadedPage, clippingText, match, nullptr, expectedTableColumn);
}

bool findClippingPageNear(Section& section, const std::string& clippingText, const uint16_t center,
                          const uint16_t radius, uint16_t& outPage, const uint8_t expectedTableColumn = UINT8_MAX) {
  if (section.pageCount == 0) return false;

  const uint16_t pageCount = static_cast<uint16_t>(section.pageCount);
  const uint16_t clampedCenter = clampSectionPage(center, pageCount);
  if (pageContainsClippingText(section, clippingText, clampedCenter, expectedTableColumn)) {
    outPage = clampedCenter;
    return true;
  }

  for (uint16_t distance = 1; distance <= radius; ++distance) {
    if (clampedCenter >= distance) {
      const uint16_t before = static_cast<uint16_t>(clampedCenter - distance);
      if (pageContainsClippingText(section, clippingText, before, expectedTableColumn)) {
        outPage = before;
        return true;
      }
    }
    const uint32_t after = static_cast<uint32_t>(clampedCenter) + distance;
    if (after < pageCount &&
        pageContainsClippingText(section, clippingText, static_cast<uint16_t>(after), expectedTableColumn)) {
      outPage = static_cast<uint16_t>(after);
      return true;
    }
  }
  return false;
}

uint16_t resolveClippingJumpPage(Section& section, const Clipping& clipping, const std::string& clippingText,
                                 const uint16_t fallbackPage) {
  if (clippingHasSourceRange(clipping)) {
    const uint16_t center = approximateRelayoutPage(clipping, section.pageCount);
    // Source positions are separate from the older visible-text progress LUT.
    // Verify nearby pages by their actual word ranges, never by repeated text.
    for (int distance = 0; distance <= 8; ++distance) {
      for (const int direction : {-1, 1}) {
        if (distance == 0 && direction == 1) continue;
        const int candidate = static_cast<int>(center) + direction * distance;
        if (candidate < 0 || candidate >= section.pageCount) continue;
        auto page = section.loadPage(candidate);
        ClippingPageMatch match;
        if (page && findClippingSourceRangeOnPage(*page, clipping, match)) return candidate;
      }
    }
    return fallbackPage;
  }
  constexpr uint16_t SEARCH_RADIUS = 8;
  if (section.pageCount == 0) return fallbackPage;

  const uint16_t pageCount = static_cast<uint16_t>(section.pageCount);
  const uint8_t expectedTableColumn = tableColumnForSelection(clipping.tableSelection);
  uint16_t resolvedPage = clampSectionPage(fallbackPage, pageCount);
  const uint16_t approximatePage = approximateRelayoutPage(clipping, pageCount);
  if (!clippingText.empty() &&
      findClippingPageNear(section, clippingText, approximatePage, SEARCH_RADIUS, resolvedPage, expectedTableColumn)) {
    return resolvedPage;
  }

  if (clipping.paragraphIndex != UINT16_MAX) {
    const auto paragraphPage = section.getPageForParagraphIndex(clipping.paragraphIndex);
    if (paragraphPage.has_value() && !clippingText.empty() &&
        findClippingPageNear(section, clippingText, clampSectionPage(*paragraphPage, pageCount), SEARCH_RADIUS,
                             resolvedPage, expectedTableColumn)) {
      return resolvedPage;
    }
  }

  if (!clippingText.empty()) {
    findClippingPageNear(section, clippingText, resolvedPage, SEARCH_RADIUS, resolvedPage, expectedTableColumn);
  }
  return resolvedPage;
}

void drawPublisherPageMarkers(const GfxRenderer& renderer, const Page& page, const int contentTop,
                              const int contentBottom, const bool foregroundBlack = true) {
  if (!SETTINGS.publisherPageNumbers || page.publisherPageMarkers.empty()) {
    return;
  }

  const int lineHeight = renderer.getLineHeight(SMALL_FONT_ID);
  const int lineStep = std::max(1, lineHeight - 2);
  const int availableHeight = contentBottom - contentTop;
  if (availableHeight <= lineHeight) {
    return;
  }

  for (const auto& marker : page.publisherPageMarkers) {
    const char* label = marker.label;
    if (!label || label[0] == '\0') {
      continue;
    }

    bool hasNonAscii = false;
    int labelLen = 0;
    int maxCharWidth = 0;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(label); *p != '\0'; p++) {
      if (*p >= 0x80) {
        hasNonAscii = true;
        break;
      }
      if (*p <= ' ') {
        continue;
      }
      const char ch[2] = {static_cast<char>(*p), '\0'};
      maxCharWidth = std::max(maxCharWidth, renderer.getTextWidth(SMALL_FONT_ID, ch));
      labelLen++;
    }

    if (labelLen == 0) {
      continue;
    }

    const int x = publisherPageNumberX(renderer);
    if (hasNonAscii) {
      const int textWidth = renderer.getTextWidth(SMALL_FONT_ID, label);
      const int maxY = contentBottom - lineHeight;
      const int y = maxY < contentTop ? contentTop : std::min(std::max(contentTop + marker.yPos, contentTop), maxY);
      renderer.drawTextRotated90CW(SMALL_FONT_ID, x, y + textWidth, label, foregroundBlack);
      continue;
    }

    const int markerHeight = lineHeight + (labelLen - 1) * lineStep;
    int y = contentTop + marker.yPos - lineHeight / 2;
    const int maxY = contentBottom - markerHeight;
    y = maxY < contentTop ? contentTop : std::min(std::max(y, contentTop), maxY);

    int row = 0;
    for (const char* p = label; *p != '\0'; p++) {
      if (static_cast<unsigned char>(*p) <= ' ') {
        continue;
      }
      const char ch[2] = {*p, '\0'};
      const int charWidth = renderer.getTextWidth(SMALL_FONT_ID, ch);
      renderer.drawText(SMALL_FONT_ID, x + (maxCharWidth - charWidth) / 2, y + row * lineStep, ch, foregroundBlack);
      row++;
    }
  }
}

uint8_t effectiveReaderLeftMargin() {
  return SETTINGS.publisherPageNumbers
             ? std::max<uint8_t>(SETTINGS.screenMarginHorizontal, PUBLISHER_PAGE_NUMBER_LEFT_MARGIN_MIN)
             : SETTINGS.screenMarginHorizontal;
}

struct ReaderViewportLayout {
  int marginTop;
  int marginRight;
  int marginBottom;
  int marginLeft;
  uint16_t viewportWidth;
  uint16_t viewportHeight;
};

// Everything a drawn-ahead page frame depends on besides the page itself.
uint32_t prerenderLayoutKey(const GfxRenderer& renderer, const ReaderViewportLayout& layout, const int fontId) {
  uint32_t key = 2166136261u;
  const auto mix = [&key](const uint32_t value) { key = (key ^ value) * 16777619u; };
  mix(static_cast<uint32_t>(renderer.getOrientation()));
  mix(static_cast<uint32_t>(layout.marginTop));
  mix(static_cast<uint32_t>(layout.marginRight));
  mix(static_cast<uint32_t>(layout.marginBottom));
  mix(static_cast<uint32_t>(layout.marginLeft));
  mix(layout.viewportWidth);
  mix(layout.viewportHeight);
  mix(static_cast<uint32_t>(fontId));
  mix(ReaderUtils::readerForegroundBlack() ? 1u : 0u);
  mix(static_cast<uint32_t>(ReaderUtils::readerBackgroundColor()));
  return key;
}

// The page the reader last put on the panel, kept in PSRAM past the reader's
// exit: reopening the book on that page copies it in instead of preparing
// glyphs and decoding images. Render task only.
struct KeptPageDrawing {
  HeapByteBuffer bw;  // the composed page, without the status bar
  // Its AA planes, when the page ran the deferred gray pass (UC8179).
  HeapByteBuffer lsb;
  HeapByteBuffer msb;
  bool planesText = false;
  uint32_t key = 0;  // keptPageKey() of the page in bw; 0 = none
};
KeptPageDrawing keptPage;

// The kept page's status bar, so a reopen can ink the whole page from Home's
// tap before the reader loads (inkKeptPageEarly). Render task fills it; the
// tap reads it under the render lock. Static: ~330 B, fixed-size text so the
// snapshot needs no heap on every page turn.
struct KeptStatusBar {
  bool filled = false;  // the last renderStatusBar(keep) fit the buffers below
  bool valid = false;   // filled, and its page is keptPage and inks on a plain Fast refresh
  bool bars = false;    // the status bar is shown
  GfxRenderer::Orientation orientation = GfxRenderer::Portrait;
  uint32_t settingsSaves = 0;
  std::string bookPath;
  ReaderStatusBarContent content;
  char bookTitle[128] = {};
  char chapterTitle[128] = {};
  char timeLeftBook[24] = {};
  char timeLeftChapter[24] = {};
};
KeptStatusBar keptStatus;
// Hash of the frame inkKeptPageEarly() put on the panel; the reader's first
// page skips its own refresh when it composes the same pixels. 0 = none.
std::atomic<uint32_t> earlyInkHash{0};

uint32_t frameHash(const GfxRenderer& renderer) {
  // The framebuffer is heap-allocated, so word-aligned.
  const auto* words = reinterpret_cast<const uint32_t*>(renderer.getFrameBuffer());
  uint32_t hash = 2166136261u;
  for (size_t i = 0; i < renderer.getBufferSize() / sizeof(uint32_t); ++i) hash = (hash ^ words[i]) * 16777619u;
  return hash | 1;
}

// Copies text the status bar draws with the built-in small font alone; false when it
// would not fit or needs a glyph the tap could only draw through the reader's SD fallback.
bool keepStatusText(const GfxRenderer& renderer, const char* text, char* out, const size_t size) {
  out[0] = '\0';
  if (!text) return true;
  const size_t len = strlen(text);
  if (len >= size) return false;
  const auto font = renderer.getFontMap().find(SMALL_FONT_ID);
  if (font == renderer.getFontMap().end()) return false;
  const auto* p = reinterpret_cast<const unsigned char*>(text);
  while (*p) {
    if (!font->second.hasCodepoint(utf8NextCodepoint(&p))) return false;
  }
  memcpy(out, text, len + 1);
  return true;
}

// Everything a composed page's pixels depend on: book, page, section layout,
// viewport, font and its rendering, colors, image mode, AA and the chapter's
// clippings. Never 0.
uint32_t keptPageKey(const GfxRenderer& renderer, const Epub& epub, const Section& section, const int spine,
                     const int fontId, const int marginTop, const int marginRight, const int marginBottom,
                     const int marginLeft) {
  uint32_t key = 2166136261u;
  const auto mix = [&key](const uint32_t value) { key = (key ^ value) * 16777619u; };
  for (const char c : epub.getCachePath()) mix(static_cast<uint8_t>(c));
  mix(static_cast<uint32_t>(spine));
  mix(static_cast<uint32_t>(section.currentPage));
  mix(section.pageCount);
  mix(section.layoutSignature());
  mix(static_cast<uint32_t>(renderer.getOrientation()));
  mix(static_cast<uint32_t>(marginTop));
  mix(static_cast<uint32_t>(marginRight));
  mix(static_cast<uint32_t>(marginBottom));
  mix(static_cast<uint32_t>(marginLeft));
  mix(static_cast<uint32_t>(fontId));
  mix(ReaderUtils::readerForegroundBlack() ? 1u : 0u);
  mix(ReaderUtils::readerBackgroundColor());
  mix(DirectPixelWriter::bwImages);
  mix(SETTINGS.screenInverted);
  mix(SETTINGS.textAntiAliasing);
  mix(SETTINGS.publisherPageNumbers);
#if CROSSDINK_SCALABLE_FONTS
  for (const char* c = SETTINGS.sdFontFamilyName; *c; ++c) mix(static_cast<uint8_t>(*c));
  const TtfRenderProfile profile = TTF_RENDER_PROFILES.profileFor(SETTINGS.sdFontFamilyName);
  mix(profile.hinting);
  mix(profile.raster);
  mix(profile.interpreter);
  mix(profile.weight);
  mix(profile.slant);
  mix(profile.stemDarkening ? 1u : 0u);
#endif
  for (const Clipping& clipping : CLIPPINGS.getClippings()) {
    if (clipping.spineIndex != static_cast<uint16_t>(spine)) continue;
    mix(clipping.startPage);
    mix(clipping.endPage);
    mix(clipping.startWordIndex);
    mix(clipping.endWordIndex);
    mix(clipping.timestamp);
    mix(clipping.textOffset);
    mix(clipping.textLength);
    mix(clipping.tableSelection);
  }
  return key != 0 ? key : 1;
}

ReaderViewportLayout computeReaderViewportLayout(GfxRenderer& renderer, const bool automaticPageTurnActive,
                                                 const bool showFootnoteHeader = false) {
  ReaderViewportLayout layout{};
  renderer.getOrientedViewableTRBL(&layout.marginTop, &layout.marginRight, &layout.marginBottom, &layout.marginLeft);
  layout.marginLeft += effectiveReaderLeftMargin();
  layout.marginRight += SETTINGS.screenMarginHorizontal;

  const int topStatusBarReservedHeight = ReaderUtils::getTopStatusBarReservedHeight(renderer);
  if (topStatusBarReservedHeight > 0) {
    layout.marginTop += std::max(static_cast<int>(SETTINGS.screenMarginVertical),
                                 topStatusBarReservedHeight + ReaderUtils::TOP_STATUS_BAR_TEXT_PADDING);
  } else {
    layout.marginTop += SETTINGS.screenMarginVertical;
  }

#if CROSSDINK_APP_CAP_TOUCH
  if (showFootnoteHeader) {
    const Rect header = TouchHeaderBackButton::compactHeaderRect(renderer);
    layout.marginTop =
        std::max(layout.marginTop, header.y + header.height + static_cast<int>(SETTINGS.screenMarginVertical));
  }
#else
  (void)showFootnoteHeader;
#endif

  layout.marginBottom += ReaderUtils::getReaderFooterReservedHeight(renderer, automaticPageTurnActive);

  layout.viewportWidth = renderer.getScreenWidth() - layout.marginLeft - layout.marginRight;
  layout.viewportHeight = renderer.getScreenHeight() - layout.marginTop - layout.marginBottom;
  return layout;
}

bool releaseReaderSdFontCachesForLowMemory(const GfxRenderer& renderer, const char* tag, const char* reason) {
  const int fontId = SETTINGS.getReaderFontId();
  if (!renderer.isSdCardFont(fontId)) {
    return false;
  }

#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 2
  const auto before = MemoryBudget::snapshot();
#endif
  if (!renderer.releaseSdCardFontForLowMemory(fontId)) {
    return false;
  }
#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 2
  const auto after = MemoryBudget::snapshot();
  LOG_DBG(tag, "Released SD font caches after %s: free=%lu->%lu maxAlloc=%lu->%lu", reason, before.freeHeap,
          after.freeHeap, before.maxAllocHeap, after.maxAllocHeap);
#endif
  return true;
}

int clampPercent(int percent) {
  if (percent < 0) {
    return 0;
  }
  if (percent > 100) {
    return 100;
  }
  return percent;
}

float clampPercent(float percent) {
  if (percent < 0.0f) {
    return 0.0f;
  }
  if (percent > 100.0f) {
    return 100.0f;
  }
  return percent;
}

bool isSnippetWhitespace(const char* word) {
  if (!word || *word == '\0') return true;
  for (const char* cursor = word; *cursor != '\0'; ++cursor) {
    if (*cursor != ' ' && *cursor != '\r' && *cursor != '\n' && *cursor != '\t') {
      return false;
    }
  }
  return true;
}

void buildBookmarkSnippet(const Page& page, char* out, const size_t outSize) {
  if (!out || outSize == 0) return;
  out[0] = '\0';
  size_t len = 0;

  for (const auto& el : page.elements) {
    if (el->getTag() != TAG_PageLine) continue;
    const auto& line = static_cast<const PageLine&>(*el);
    if (!line.getBlock()) continue;
    const auto& block = *line.getBlock();
    for (uint16_t i = 0; i < block.wordCount(); ++i) {
      const char* word = block.wordText(i);
      if (isSnippetWhitespace(word)) continue;
      const size_t separatorLen = len > 0 ? 1 : 0;
      const size_t wordLen = std::strlen(word);
      if (len + separatorLen + wordLen >= outSize) return;
      if (separatorLen > 0) out[len++] = ' ';
      memcpy(out + len, word, wordLen);
      len += wordLen;
      out[len] = '\0';
    }
  }
}

uint16_t clampAutoPageTurnIntervalSeconds(const uint16_t seconds) {
  return std::clamp(seconds, MIN_AUTO_PAGE_TURN_INTERVAL_S, MAX_AUTO_PAGE_TURN_INTERVAL_S);
}

// reader_settings.bin is built and parsed in RAM: it goes through HeldWrites,
// which holds it until sleep instead of writing the card on the loop.
struct SettingsBytes {
  uint8_t* data;
  size_t len;
  size_t pos = 0;
};

bool readExact(SettingsBytes& file, void* data, const size_t size) {
  if (file.len - file.pos < size) return false;
  memcpy(data, file.data + file.pos, size);
  file.pos += size;
  return true;
}

bool writeExact(SettingsBytes& file, const void* data, const size_t size) {
  if (file.len - file.pos < size) return false;
  memcpy(file.data + file.pos, data, size);
  file.pos += size;
  return true;
}

bool readU8(SettingsBytes& file, uint8_t& value) { return readExact(file, &value, sizeof(value)); }

bool writeU8(SettingsBytes& file, const uint8_t value) { return writeExact(file, &value, sizeof(value)); }

bool readU16(SettingsBytes& file, uint16_t& value) {
  uint8_t data[2] = {};
  if (!readExact(file, data, sizeof(data))) return false;
  value = static_cast<uint16_t>(data[0]) | (static_cast<uint16_t>(data[1]) << 8);
  return true;
}

bool writeU16(SettingsBytes& file, const uint16_t value) {
  const uint8_t data[2] = {static_cast<uint8_t>(value & 0xFF), static_cast<uint8_t>((value >> 8) & 0xFF)};
  return writeExact(file, data, sizeof(data));
}

bool readU32(SettingsBytes& file, uint32_t& value) {
  uint8_t data[4] = {};
  if (!readExact(file, data, sizeof(data))) return false;
  value = static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
          (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
  return true;
}

bool writeU32(SettingsBytes& file, const uint32_t value) {
  const uint8_t data[4] = {static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8),
                           static_cast<uint8_t>(value >> 16), static_cast<uint8_t>(value >> 24)};
  return writeExact(file, data, sizeof(data));
}

void captureReaderSettings(EpubReaderActivity::ReaderSettingsSnapshot& out) {
  out.fontFamily = SETTINGS.fontFamily;
  out.readerFontPointSize = SETTINGS.readerFontPointSize;
  out.lineHeightPercent = SETTINGS.lineHeightPercent;
  out.wordSpacing = SETTINGS.wordSpacing;
  out.characterSpacing = SETTINGS.characterSpacing;
  out.orientation = SETTINGS.orientation;
  out.screenMarginVertical = SETTINGS.screenMarginVertical;
  out.screenMarginHorizontal = SETTINGS.screenMarginHorizontal;
  out.publisherPageNumbers = SETTINGS.publisherPageNumbers;
  out.paragraphAlignment = SETTINGS.paragraphAlignment;
  out.embeddedStyle = SETTINGS.embeddedStyle;
  out.publisherFonts = SETTINGS.publisherFonts;
  out.hyphenationEnabled = SETTINGS.hyphenationEnabled;
  out.textAntiAliasing = SETTINGS.textAntiAliasing;
  out.imageRendering = SETTINGS.imageRendering;
  out.extraParagraphSpacing = SETTINGS.extraParagraphSpacing;
  out.forceParagraphIndents = SETTINGS.forceParagraphIndents;
  out.focusReadingEnabled = SETTINGS.focusReadingEnabled;
  out.guideReadingEnabled = SETTINGS.guideReadingEnabled;
  out.epubRenderMode = normalizeRenderModeRaw(SETTINGS.epubRenderMode);
  std::strncpy(out.sdFontFamilyName, SETTINGS.sdFontFamilyName, sizeof(out.sdFontFamilyName) - 1);
  out.sdFontFamilyName[sizeof(out.sdFontFamilyName) - 1] = '\0';
}

void applyReaderSettings(const EpubReaderActivity::ReaderSettingsSnapshot& in) {
  SETTINGS.fontFamily = in.fontFamily < CrossPointSettings::BUILTIN_FONT_COUNT ? in.fontFamily : SETTINGS.fontFamily;
  std::strncpy(SETTINGS.sdFontFamilyName, in.sdFontFamilyName, sizeof(SETTINGS.sdFontFamilyName) - 1);
  SETTINGS.sdFontFamilyName[sizeof(SETTINGS.sdFontFamilyName) - 1] = '\0';
  if (in.readerFontPointSize < CrossPointSettings::MIN_READER_FONT_POINT_SIZE) {
    if (in.sdFontFamilyName[0] != '\0') {
      SETTINGS.readerFontPointSize = sdFontSystem.resolveLegacySizeStep(in.sdFontFamilyName, in.readerFontPointSize);
    } else {
      SETTINGS.readerFontPointSize = CrossPointSettings::getReaderFontPointSize(
          static_cast<CrossPointSettings::FONT_SIZE>(in.readerFontPointSize));
    }
  } else {
    SETTINGS.readerFontPointSize = in.readerFontPointSize;
  }
  SETTINGS.lineHeightPercent = CrossPointSettings::clampedLineHeightPercent(in.lineHeightPercent);
  SETTINGS.wordSpacing = std::min<uint8_t>(in.wordSpacing, CrossPointSettings::MAX_WORD_SPACING);
  SETTINGS.characterSpacing = std::min<uint8_t>(in.characterSpacing, CrossPointSettings::MAX_CHARACTER_SPACING);
  SETTINGS.orientation = in.orientation < CrossPointSettings::ORIENTATION_COUNT ? in.orientation : SETTINGS.orientation;
  SETTINGS.screenMarginVertical = std::clamp<uint8_t>(in.screenMarginVertical, CrossPointSettings::MIN_SCREEN_MARGIN,
                                                      CrossPointSettings::MAX_SCREEN_MARGIN);
  SETTINGS.screenMarginHorizontal = std::clamp<uint8_t>(
      in.screenMarginHorizontal, CrossPointSettings::MIN_SCREEN_MARGIN, CrossPointSettings::MAX_SCREEN_MARGIN);
  SETTINGS.publisherPageNumbers = in.publisherPageNumbers ? 1 : 0;
  SETTINGS.paragraphAlignment = in.paragraphAlignment < CrossPointSettings::PARAGRAPH_ALIGNMENT_COUNT
                                    ? in.paragraphAlignment
                                    : SETTINGS.paragraphAlignment;
  SETTINGS.embeddedStyle = in.embeddedStyle ? 1 : 0;
  SETTINGS.publisherFonts = in.publisherFonts <= static_cast<uint8_t>(PublisherFonts::All) ? in.publisherFonts : 0;
  SETTINGS.hyphenationEnabled = in.hyphenationEnabled ? 1 : 0;
  SETTINGS.textAntiAliasing =
      in.textAntiAliasing < CrossPointSettings::TEXT_AA_COUNT ? in.textAntiAliasing : CrossPointSettings::TEXT_AA_SHARP;
  SETTINGS.imageRendering =
      in.imageRendering < CrossPointSettings::IMAGE_RENDERING_COUNT ? in.imageRendering : SETTINGS.imageRendering;
  SETTINGS.extraParagraphSpacing = in.extraParagraphSpacing ? 1 : 0;
  SETTINGS.forceParagraphIndents = in.forceParagraphIndents ? 1 : 0;
  SETTINGS.focusReadingEnabled = in.focusReadingEnabled ? 1 : 0;
  SETTINGS.guideReadingEnabled = in.guideReadingEnabled ? 1 : 0;
  SETTINGS.epubRenderMode = normalizeRenderModeRaw(in.epubRenderMode);
}

using ReaderSettingsSnapshot = EpubReaderActivity::ReaderSettingsSnapshot;
constexpr std::array<uint8_t ReaderSettingsSnapshot::*, 19> READER_SETTING_FIELDS = {
    &ReaderSettingsSnapshot::fontFamily,
    &ReaderSettingsSnapshot::readerFontPointSize,
    &ReaderSettingsSnapshot::lineHeightPercent,
    &ReaderSettingsSnapshot::wordSpacing,
    &ReaderSettingsSnapshot::orientation,
    &ReaderSettingsSnapshot::screenMarginVertical,
    &ReaderSettingsSnapshot::screenMarginHorizontal,
    &ReaderSettingsSnapshot::publisherPageNumbers,
    &ReaderSettingsSnapshot::paragraphAlignment,
    &ReaderSettingsSnapshot::embeddedStyle,
    &ReaderSettingsSnapshot::hyphenationEnabled,
    &ReaderSettingsSnapshot::textAntiAliasing,
    &ReaderSettingsSnapshot::imageRendering,
    &ReaderSettingsSnapshot::extraParagraphSpacing,
    &ReaderSettingsSnapshot::forceParagraphIndents,
    &ReaderSettingsSnapshot::focusReadingEnabled,
    &ReaderSettingsSnapshot::guideReadingEnabled,
    &ReaderSettingsSnapshot::characterSpacing,
    &ReaderSettingsSnapshot::publisherFonts,
};
// Bits follow CrossInk's v12 layout: 17 was the per-book indexing method (reserved,
// ignored), 18 is its image grayscale (ignored here), 19 the SD font, 20 character spacing.
constexpr uint32_t CROSSINK_IMAGE_GRAYSCALE_OVERRIDE = 1U << 18;
constexpr uint32_t SD_FONT_FAMILY_OVERRIDE = 1U << 19;
constexpr uint32_t CHARACTER_SPACING_OVERRIDE = 1U << 20;
constexpr uint32_t PUBLISHER_FONTS_OVERRIDE = 1U << 21;
constexpr uint32_t ALL_READER_SETTING_OVERRIDES =
    ((PUBLISHER_FONTS_OVERRIDE << 1) - 1) & ~CROSSINK_IMAGE_GRAYSCALE_OVERRIDE;
constexpr uint32_t readerSettingBit(size_t index) { return index < 17 ? 1U << index : 1U << (index + 3); }
static_assert(READER_SETTING_FIELDS.size() == 19, "update readerSettingBit for new fields");
constexpr uint32_t READER_FONT_OVERRIDES = (1U << 0) | (1U << 1) | SD_FONT_FAMILY_OVERRIDE;
// Anti-aliasing changes the page drawing, but not its saved line/page layout.
constexpr uint32_t READER_LAYOUT_SETTING_OVERRIDES = ALL_READER_SETTING_OVERRIDES & ~(1U << 11);
constexpr uint32_t SAFE_MODE_SETTING_OVERRIDES = (1U << 9) | (1U << 15) | (1U << 16);

uint32_t changedReaderSettingsMask(const ReaderSettingsSnapshot& current, const ReaderSettingsSnapshot& global) {
  uint32_t mask = 0;
  for (size_t i = 0; i < READER_SETTING_FIELDS.size(); ++i) {
    const auto field = READER_SETTING_FIELDS[i];
    if (current.*field != global.*field) mask |= readerSettingBit(i);
  }
  if (std::strcmp(current.sdFontFamilyName, global.sdFontFamilyName) != 0) mask |= SD_FONT_FAMILY_OVERRIDE;
  return mask;
}

void applyReaderSettingsOverrides(ReaderSettingsSnapshot& target, const ReaderSettingsSnapshot& book,
                                  const uint32_t mask) {
  for (size_t i = 0; i < READER_SETTING_FIELDS.size(); ++i) {
    if (mask & readerSettingBit(i)) {
      const auto field = READER_SETTING_FIELDS[i];
      target.*field = book.*field;
    }
  }
  if (mask & SD_FONT_FAMILY_OVERRIDE) {
    std::memcpy(target.sdFontFamilyName, book.sdFontFamilyName, sizeof(target.sdFontFamilyName));
  }
}

using BookReaderSettingsData = EpubReaderActivity::BookReaderSettingsData;

bool readReaderSettingsSnapshot(SettingsBytes& file, EpubReaderActivity::ReaderSettingsSnapshot& out,
                                const bool includesWordSpacing, const bool includesIndexingMethod,
                                const bool includesSplitScreenMargins, const bool includesLegacyReaderDarkMode) {
  if (!(readU8(file, out.fontFamily) && readU8(file, out.readerFontPointSize) && readU8(file, out.lineHeightPercent) &&
        (!includesWordSpacing || readU8(file, out.wordSpacing)) && readU8(file, out.orientation))) {
    return false;
  }

  uint8_t legacyScreenMargin = CrossPointSettings::MIN_SCREEN_MARGIN;
  const bool marginsRead = includesSplitScreenMargins
                               ? readU8(file, out.screenMarginVertical) && readU8(file, out.screenMarginHorizontal)
                               : readU8(file, legacyScreenMargin);
  if (!includesSplitScreenMargins) {
    out.screenMarginVertical = legacyScreenMargin;
    out.screenMarginHorizontal = legacyScreenMargin;
  }
  // Versions 2-8 wrote a per-book Dark Mode byte. Consume it to preserve
  // their remaining reader settings, but never let one book change the
  // global display inversion setting.
  uint8_t discardedLegacyReaderDarkMode = 0;
  if (!(marginsRead && readU8(file, out.publisherPageNumbers) && readU8(file, out.paragraphAlignment) &&
        readU8(file, out.embeddedStyle) && readU8(file, out.hyphenationEnabled) && readU8(file, out.textAntiAliasing) &&
        (!includesLegacyReaderDarkMode || readU8(file, discardedLegacyReaderDarkMode)) &&
        readU8(file, out.imageRendering) && readU8(file, out.extraParagraphSpacing) &&
        readU8(file, out.forceParagraphIndents) && readU8(file, out.focusReadingEnabled) &&
        readU8(file, out.guideReadingEnabled))) {
    return false;
  }
  if (!readU8(file, out.epubRenderMode)) {
    return false;
  }
  out.epubRenderMode = normalizeRenderModeRaw(out.epubRenderMode);
  // Former indexing method byte; IncreMENTAL is the only method now.
  uint8_t discardedIndexingMethod = 0;
  if (includesIndexingMethod && !readU8(file, discardedIndexingMethod)) {
    return false;
  }
  return readExact(file, out.sdFontFamilyName, sizeof(out.sdFontFamilyName));
}

bool writeReaderSettingsSnapshot(SettingsBytes& file, const EpubReaderActivity::ReaderSettingsSnapshot& in) {
  return writeU8(file, in.fontFamily) && writeU8(file, in.readerFontPointSize) && writeU8(file, in.lineHeightPercent) &&
         writeU8(file, std::min<uint8_t>(in.wordSpacing, CrossPointSettings::MAX_WORD_SPACING)) &&
         writeU8(file, in.orientation) && writeU8(file, in.screenMarginVertical) &&
         writeU8(file, in.screenMarginHorizontal) && writeU8(file, in.publisherPageNumbers) &&
         writeU8(file, in.paragraphAlignment) && writeU8(file, in.embeddedStyle) &&
         writeU8(file, in.hyphenationEnabled) && writeU8(file, in.textAntiAliasing) &&
         writeU8(file, in.imageRendering) && writeU8(file, in.extraParagraphSpacing) &&
         writeU8(file, in.forceParagraphIndents) && writeU8(file, in.focusReadingEnabled) &&
         writeU8(file, in.guideReadingEnabled) && writeU8(file, normalizeRenderModeRaw(in.epubRenderMode)) &&
         writeU8(file, INDEXING_METHOD_INCREMENTAL_MENTAL) &&
         writeExact(file, in.sdFontFamilyName, sizeof(in.sdFontFamilyName));
}

BookReaderSettingsData loadBookReaderSettingsFile(const std::string& cachePath) {
  BookReaderSettingsData data;
  captureReaderSettings(data.readerSettings);
  std::strncpy(data.dictionarySdFontFamilyName, SETTINGS.dictionarySdFontFamilyName,
               sizeof(data.dictionarySdFontFamilyName) - 1);
  data.dictionarySdFontFamilyName[sizeof(data.dictionarySdFontFamilyName) - 1] = '\0';
  data.dictionaryFontPointSize = SETTINGS.dictionaryFontPointSize;

  const std::string path = cachePath + READER_SETTINGS_FILE_NAME;
  uint8_t bytes[READER_SETTINGS_MAX_BYTES];
  const int len =
      PersistableStoreBase::recoverBackup(path.c_str()) ? HeldWrites::readFile("ERS", path, bytes, sizeof(bytes)) : -1;
  if (len < 0) return data;
  SettingsBytes file{bytes, static_cast<size_t>(len)};

  uint8_t version = 0;
  if (!readU8(file, version)) {
    LOG_DBG("ERS", "Reader settings missing version, using defaults");
    return data;
  }

  if (version == LEGACY_READER_SETTINGS_FILE_VERSION) {
    uint16_t seconds = 0;
    if (readU16(file, seconds) && seconds != 0) {
      data.hasAutoPageTurnInterval = true;
      data.autoPageTurnSeconds = clampAutoPageTurnIntervalSeconds(seconds);
    }
    return data;
  }

  if (version != PRE_WORD_SPACING_READER_SETTINGS_FILE_VERSION &&
      version != PRE_INDEXING_METHOD_READER_SETTINGS_FILE_VERSION &&
      version != PRE_DICTIONARY_FONT_READER_SETTINGS_FILE_VERSION &&
      version != PRE_POINT_SIZE_READER_SETTINGS_FILE_VERSION &&
      version != PRE_DICTIONARY_FONT_SIZE_READER_SETTINGS_FILE_VERSION &&
      version != PRE_SPLIT_SCREEN_MARGIN_READER_SETTINGS_FILE_VERSION &&
      version != PRE_GLOBAL_DARK_MODE_READER_SETTINGS_FILE_VERSION &&
      version != PRE_FIELD_OVERRIDES_READER_SETTINGS_FILE_VERSION &&
      version != PRE_CHARACTER_SPACING_READER_SETTINGS_FILE_VERSION &&
      version != PRE_PUBLISHER_FONTS_READER_SETTINGS_FILE_VERSION && version != READER_SETTINGS_FILE_VERSION) {
    LOG_DBG("ERS", "Reader settings version mismatch, using defaults");
    return data;
  }

  uint8_t flags = 0;
  uint16_t seconds = 0;
  uint8_t renderMode = static_cast<uint8_t>(EpubRenderMode::CrossDinkDefault);
  EpubReaderActivity::ReaderSettingsSnapshot snapshot;
  bool ok = readU8(file, flags) && readU16(file, seconds);
  if (ok) {
    ok = readU8(file, renderMode);
  }
  if (ok) {
    ok = readReaderSettingsSnapshot(file, snapshot, version >= PRE_INDEXING_METHOD_READER_SETTINGS_FILE_VERSION,
                                    version >= PRE_DICTIONARY_FONT_READER_SETTINGS_FILE_VERSION,
                                    version >= PRE_GLOBAL_DARK_MODE_READER_SETTINGS_FILE_VERSION,
                                    version <= PRE_GLOBAL_DARK_MODE_READER_SETTINGS_FILE_VERSION);
  }
  if (ok && version >= PRE_POINT_SIZE_READER_SETTINGS_FILE_VERSION) {
    ok = readExact(file, data.dictionarySdFontFamilyName, sizeof(data.dictionarySdFontFamilyName));
  }
  if (ok && version >= PRE_SPLIT_SCREEN_MARGIN_READER_SETTINGS_FILE_VERSION) {
    ok = readU8(file, data.dictionaryFontPointSize);
  }
  uint32_t overrideMask = 0;
  if (ok && version >= PRE_CHARACTER_SPACING_READER_SETTINGS_FILE_VERSION) {
    const uint32_t validMask = version == PRE_CHARACTER_SPACING_READER_SETTINGS_FILE_VERSION ? (1U << 19) - 1
                               : version == PRE_PUBLISHER_FONTS_READER_SETTINGS_FILE_VERSION
                                   ? (1U << 21) - 1
                                   : ALL_READER_SETTING_OVERRIDES | CROSSINK_IMAGE_GRAYSCALE_OVERRIDE;
    ok = readU32(file, overrideMask) && (overrideMask & ~validMask) == 0;
    if (version == PRE_CHARACTER_SPACING_READER_SETTINGS_FILE_VERSION) {
      // Version 10 used bit 18 for the SD font; version 12 moves it to bit 19.
      const bool hasSdFontOverride = (overrideMask & (1U << 18)) != 0;
      overrideMask &= ~(1U << 18);
      if (hasSdFontOverride) overrideMask |= SD_FONT_FAMILY_OVERRIDE;
    }
    overrideMask &= ~CROSSINK_IMAGE_GRAYSCALE_OVERRIDE;
  }
  if (ok && version >= PRE_PUBLISHER_FONTS_READER_SETTINGS_FILE_VERSION) {
    uint8_t imageGrayscale = 0;  // CrossInk's image grayscale byte; CrossDink has no such setting.
    ok = readU8(file, imageGrayscale) && readU8(file, snapshot.characterSpacing) &&
         snapshot.characterSpacing <= CrossPointSettings::MAX_CHARACTER_SPACING;
  }
  if (ok && version >= READER_SETTINGS_FILE_VERSION) {
    ok = readU8(file, snapshot.publisherFonts) && snapshot.publisherFonts <= static_cast<uint8_t>(PublisherFonts::All);
  }
  if (!ok) {
    LOG_ERR("ERS", "Reader settings file is truncated, using defaults");
    return data;
  }

  if ((flags & READER_SETTINGS_FLAG_AUTO_PAGE_TURN) && seconds != 0) {
    data.hasAutoPageTurnInterval = true;
    data.autoPageTurnSeconds = clampAutoPageTurnIntervalSeconds(seconds);
  }
  if (flags & READER_SETTINGS_FLAG_CUSTOM) {
    // Older records owned the entire snapshot. New records only own the fields
    // the reader actually changed, so unrelated global defaults still apply.
    data.readerSettingsOverrideMask =
        version < PRE_CHARACTER_SPACING_READER_SETTINGS_FILE_VERSION
            ? ALL_READER_SETTING_OVERRIDES & ~(CHARACTER_SPACING_OVERRIDE | PUBLISHER_FONTS_OVERRIDE)
            : overrideMask;
    data.hasCustomReaderSettings = data.readerSettingsOverrideMask != 0;
    applyReaderSettingsOverrides(data.readerSettings, snapshot, data.readerSettingsOverrideMask);
  }
  data.hasSafeModeOverride = (flags & READER_SETTINGS_FLAG_SAFE_MODE) != 0;
  if (flags & READER_SETTINGS_FLAG_RENDER_MODE) {
    data.hasRenderModeOverride = true;
    data.renderMode = normalizeRenderModeRaw(renderMode);
  }
  if (flags & READER_SETTINGS_FLAG_DICTIONARY_FONT) {
    data.dictionarySdFontFamilyName[sizeof(data.dictionarySdFontFamilyName) - 1] = '\0';
    data.hasDictionaryFontOverride = data.dictionarySdFontFamilyName[0] != '\0';
  }
  if (!data.hasDictionaryFontOverride) {
    std::strncpy(data.dictionarySdFontFamilyName, SETTINGS.dictionarySdFontFamilyName,
                 sizeof(data.dictionarySdFontFamilyName) - 1);
    data.dictionarySdFontFamilyName[sizeof(data.dictionarySdFontFamilyName) - 1] = '\0';
    data.dictionaryFontPointSize = SETTINGS.dictionaryFontPointSize;
  }
  return data;
}

bool saveBookReaderSettingsFile(const std::string& cachePath, const BookReaderSettingsData& data) {
  // Held until sleep, then rewritten in place: one sector, and a torn record
  // fails the loader's checks and falls back to the global settings.
  const std::string path = cachePath + READER_SETTINGS_FILE_NAME;
  uint8_t bytes[READER_SETTINGS_MAX_BYTES];
  SettingsBytes file{bytes, sizeof(bytes)};

  uint8_t flags = 0;
  if (data.readerSettingsOverrideMask != 0) flags |= READER_SETTINGS_FLAG_CUSTOM;
  if (data.hasSafeModeOverride) flags |= READER_SETTINGS_FLAG_SAFE_MODE;
  if (data.hasAutoPageTurnInterval) flags |= READER_SETTINGS_FLAG_AUTO_PAGE_TURN;
  if (data.hasRenderModeOverride) flags |= READER_SETTINGS_FLAG_RENDER_MODE;
  if (data.hasDictionaryFontOverride && data.dictionarySdFontFamilyName[0] != '\0') {
    flags |= READER_SETTINGS_FLAG_DICTIONARY_FONT;
  }
  const uint16_t clampedSeconds = clampAutoPageTurnIntervalSeconds(data.autoPageTurnSeconds);
  EpubReaderActivity::ReaderSettingsSnapshot normalizedReaderSettings = data.readerSettings;
  normalizedReaderSettings.epubRenderMode = normalizeRenderModeRaw(data.renderMode);
  const bool ok = writeU8(file, READER_SETTINGS_FILE_VERSION) && writeU8(file, flags) &&
                  writeU16(file, clampedSeconds) && writeU8(file, normalizeRenderModeRaw(data.renderMode)) &&
                  writeReaderSettingsSnapshot(file, normalizedReaderSettings) &&
                  writeExact(file, data.dictionarySdFontFamilyName, sizeof(data.dictionarySdFontFamilyName)) &&
                  writeU8(file, data.dictionaryFontPointSize) &&
                  writeU32(file, data.readerSettingsOverrideMask & ALL_READER_SETTING_OVERRIDES) &&
                  writeU8(file, 1) &&  // CrossInk's image grayscale byte, at its default.
                  writeU8(file, std::min<uint8_t>(normalizedReaderSettings.characterSpacing,
                                                  CrossPointSettings::MAX_CHARACTER_SPACING)) &&
                  writeU8(file, normalizedReaderSettings.publisherFonts);
  if (!ok) {
    LOG_ERR("ERS", "Reader settings record outgrew its buffer");
    return false;
  }
  if (!HeldWrites::saveFile(path.c_str(), bytes, file.pos, /*hold=*/true)) {
    LOG_ERR("ERS", "Could not save reader settings");
    return false;
  }
  return true;
}

bool saveBookRenderModeForCache(const std::string& cachePath, const uint8_t renderMode) {
  BookReaderSettingsData data = loadBookReaderSettingsFile(cachePath);
  data.hasRenderModeOverride = true;
  data.renderMode = normalizeRenderModeRaw(renderMode);
  data.readerSettings.epubRenderMode = data.renderMode;
  return saveBookReaderSettingsFile(cachePath, data);
}

bool saveSafeModeReaderSettingsForCache(const std::string& cachePath) {
  BookReaderSettingsData data = loadBookReaderSettingsFile(cachePath);
  // Safe Mode only owns its reduced layout features. Keep every other field's
  // existing override mask so inherited fonts and margins can still change.
  data.hasSafeModeOverride = true;
  data.hasRenderModeOverride = true;
  data.renderMode = normalizeRenderModeRaw(SETTINGS.epubRenderMode);
  return saveBookReaderSettingsFile(cachePath, data);
}

class ScopedReaderSettingsRestore {
 public:
  ScopedReaderSettingsRestore() { captureReaderSettings(snapshot); }
  ~ScopedReaderSettingsRestore() { applyReaderSettings(snapshot); }

 private:
  EpubReaderActivity::ReaderSettingsSnapshot snapshot;
};

// SD card folder finished books are moved into. Single source of truth for the path.
constexpr char READ_FOLDER[] = "/Read";

// True if path is inside READ_FOLDER (starts with "<READ_FOLDER>/"). Non-allocating so
// it is cheap to call from loop(), and avoids reintroducing a separate "/Read/" literal.
bool isInReadFolder(const std::string& path) {
  constexpr size_t n = sizeof(READ_FOLDER) - 1;  // excludes NUL
  return path.size() > n && path.compare(0, n, READ_FOLDER) == 0 && path[n] == '/';
}

// Relocate a finished book into /Read/, then migrate path-keyed state such as
// cache files, bookmarks, recents, and resume path.
void moveFinishedBookToReadFolder(const std::string& srcPath, const std::string& dstPath,
                                  const std::string& oldCachePath, const std::string& title,
                                  const std::string& author) {
  LOG_INF("ERS", "Moving finished epub: %s -> %s", srcPath.c_str(), dstPath.c_str());
  if (!bookkey::moveFile(srcPath, dstPath)) {
    LOG_ERR("ERS", "Failed to move finished book to '/Read' folder");
    snprintf(APP_STATE.pendingAlertTitle, sizeof(APP_STATE.pendingAlertTitle), "%s", tr(STR_MOVE_TO_READ_FAILED_TITLE));
    snprintf(APP_STATE.pendingAlertBody, sizeof(APP_STATE.pendingAlertBody), tr(STR_MOVE_TO_READ_FAILED_BODY),
             title.c_str());
    APP_STATE.pendingAlertGoHomeOnBack.store(false, std::memory_order_relaxed);
    APP_STATE.hasPendingAlert.store(true, std::memory_order_release);
    return;
  }

  BookMoveUtils::migrateMovedEpubState(srcPath, dstPath, oldCachePath, title, author,
                                       !SETTINGS.removeReadBooksFromRecents);
}

}  // namespace

EpubReaderActivity::BookReaderSettingsData EpubReaderActivity::readBookReaderSettings(const Epub& epub) {
  return loadBookReaderSettingsFile(epub.getCachePath());
}

bool EpubReaderActivity::bookUsesLandscapeLayout(const Epub& epub) {
  const auto orientation = ReaderUtils::toRendererOrientation(readBookReaderSettings(epub).readerSettings.orientation);
  return orientation == GfxRenderer::LandscapeClockwise || orientation == GfxRenderer::LandscapeCounterClockwise;
}

uint8_t EpubReaderActivity::loadBookRenderMode(const std::string& filePath) {
  Epub epub(filePath, "/.crossdink");
  epub.setupCacheDir();
  return loadBookRenderMode(epub);
}

uint8_t EpubReaderActivity::loadBookRenderMode(const Epub& epub) {
  const BookReaderSettingsData data = loadBookReaderSettingsFile(epub.getCachePath());
  return data.hasRenderModeOverride ? normalizeRenderModeRaw(data.renderMode)
                                    : static_cast<uint8_t>(EpubRenderMode::CrossDinkDefault);
}

bool EpubReaderActivity::saveBookRenderMode(const std::string& filePath, const uint8_t renderMode) {
  Epub epub(filePath, "/.crossdink");
  epub.setupCacheDir();
  return saveBookRenderModeForCache(epub.getCachePath(), renderMode);
}

bool EpubReaderActivity::resetBookReaderSettings(const std::string& filePath) {
  Epub epub(filePath, "/.crossdink");
  const std::string settingsPath = epub.getCachePath() + READER_SETTINGS_FILE_NAME;
  HeldWrites::dropFile(settingsPath.c_str());
  if (!Storage.exists(settingsPath.c_str())) {
    return true;
  }
  if (!Storage.remove(settingsPath.c_str())) {
    LOG_ERR("ERS", "Failed to reset reader settings: %s", settingsPath.c_str());
    return false;
  }
  LOG_INF("ERS", "Reset reader settings: %s", settingsPath.c_str());
  return true;
}

float EpubReaderActivity::getCurrentBookProgressPercent() const {
  const int totalPages = section ? section->estimatedTotalPages() : 0;
  if (activeFootnotePreview || !epub || !section || totalPages == 0 || epub->getBookSize() == 0) {
    return 0.0f;
  }

  const float chapterProgress = static_cast<float>(section->currentPage) / static_cast<float>(totalPages);
  return epub->calculateProgress(currentSpineIndex, chapterProgress) * 100.0f;
}

void EpubReaderActivity::pauseReadingPaceTimer(const char* reason) {
  if (!activeFootnotePreview) {
    recordCurrentPageReadingTime(reason);
  }
  pageShownAtMs = 0UL;
  paceSampleWarmupPending = true;
}

void EpubReaderActivity::commitReadingStatsSession() {
  if (!statsTrackingActive) return;
  recordCurrentPageReadingTime("session_commit");
  readingSessionJournal.flush();
  commitReadingSession(stats, globalStats, sessionReadingSeconds, &readingSessionDates);
  sessionReadingSeconds = 0;
  readingSessionDates.reset();
}

void EpubReaderActivity::syncStatsTrackingState() {
  const bool enabled = SETTINGS.shouldTrackReadingStats() && bookStatsEnabled;
  if (enabled == statsTrackingActive) return;
  if (statsTrackingActive && !enabled && epub) {
    commitReadingStatsSession();
    pendingStatsCommit = true;
    ReaderExitSave::flushStats();  // held stats from the last close land first
    if (stats.save(epub->getCachePath())) {
      globalStats.save();
      pendingStatsCommit = false;
    }
  }
  statsTrackingActive = enabled;
  sessionReadingSeconds = 0;
  dailyReadingSession.reset();
  readingSessionDates.reset();
  pageShownAtMs = section && !activeFootnotePreview ? millis() : 0UL;
  startDailyReadingInterval();
  armReadingPaceWarmup("stats_toggle");
}

void EpubReaderActivity::resumeReadingPaceTimer(const char*) {
  if (activeFootnotePreview) {
    pageShownAtMs = 0UL;
    return;
  }
  if (section && section->pageCount > 0 && section->currentPage >= 0 && section->currentPage < section->pageCount) {
    pageShownAtMs = millis();
    startDailyReadingInterval();
  } else {
    pageShownAtMs = 0UL;
  }
}

void EpubReaderActivity::onInputLockChanged(const bool locked) {
  if (locked) {
    clearPendingManualPageTurns(true, "lock");
    pauseReadingPaceTimer("quick_lock");
    // notifyInputLockChanged also visits stacked readers; only the visible
    // reader may prepare the frame main.cpp will paint the lock badge onto.
    if (activityManager.isCurrentActivity(this)) restoreStalePageBufferForInputLock();
  } else {
    resumeReadingPaceTimer("quick_lock");
  }
}

bool EpubReaderActivity::handleQuickLockUnlock(const QuickLockTrigger trigger) {
  if (trigger == QuickLockTrigger::LongMenu) {
    if (longPressMenuHandled) {
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
          !mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
        longPressMenuHandled = false;
      }
      return true;
    }
    if (SETTINGS.longPressMenuAction == CrossPointSettings::LONG_MENU_QUICK_LOCK &&
        mappedInput.isPressed(MappedInputManager::Button::Confirm) && mappedInput.getHeldTime() >= longPressMenuMs) {
      longPressMenuHandled = true;
      handleGlobalPowerButtonAction(CrossPointSettings::SHORT_PWRBTN::QUICK_LOCK, QuickLockTrigger::LongMenu);
      return true;
    }
    return false;
  }

  if (trigger == QuickLockTrigger::LongBack) {
    if (longPressBackHandled) {
      if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
          !mappedInput.isPressed(MappedInputManager::Button::Back)) {
        longPressBackHandled = false;
      }
      return true;
    }
    if (SETTINGS.longPressBackAction == CrossPointSettings::LONG_MENU_QUICK_LOCK &&
        mappedInput.isPressed(MappedInputManager::Button::Back) &&
        mappedInput.getHeldTime() >= ReaderUtils::GO_HOME_MS) {
      longPressBackHandled = true;
      mappedInput.suppressNextBackRelease();
      handleGlobalPowerButtonAction(CrossPointSettings::SHORT_PWRBTN::QUICK_LOCK, QuickLockTrigger::LongBack);
      return true;
    }
    return false;
  }

  return false;
}

void EpubReaderActivity::armReadingPaceWarmup(const char*) { paceSampleWarmupPending = true; }

bool EpubReaderActivity::forwardPageReadElapsed(uint32_t& seconds, const char*) const {
  seconds = 0;
  if (activeFootnotePreview || pageShownAtMs == 0UL) {
    return false;
  }

  const unsigned long elapsedMs = millis() - pageShownAtMs;
  if (elapsedMs < MIN_READING_STATS_PAGE_MS) {
    return false;
  }

  seconds = static_cast<uint32_t>(elapsedMs / 1000UL);
  return true;
}

bool EpubReaderActivity::currentPageReadingSecondsForStats(uint32_t& seconds, const char* source) const {
  seconds = 0;
  if (activeFootnotePreview || !statsTrackingActive || pageShownAtMs == 0UL) {
    return false;
  }

  return readingStatsIntervalSeconds(millis(), pageShownAtMs, SETTINGS.getReadingIdleTimeThresholdSeconds(), seconds);
}

void EpubReaderActivity::recordCurrentPageReadingTime(const char* source) {
  if (activeFootnotePreview) {
    pageShownAtMs = 0UL;
    return;
  }
  uint32_t seconds = 0;
  if (currentPageReadingSecondsForStats(seconds, source)) {
    sessionReadingSeconds = sessionReadingSeconds > UINT32_MAX - seconds ? UINT32_MAX : sessionReadingSeconds + seconds;
    ReadingStatsDateTime end;
    getCurrentLocalDailyReadingDateTime(end);
    readingSessionDates.accept(end, SETTINGS.clockUtcOffsetQ, seconds);
    if (epub && !readingSessionJournal.accept(epub->getPath().c_str(), end, SETTINGS.clockUtcOffsetQ, seconds)) {
      LOG_ERR("SessionStats", "Reading session not journaled");
    }
    if (!dailyReadingSession.accept(end, SETTINGS.clockUtcOffsetQ, seconds, sessionReadingSeconds)) {
      LOG_ERR("DailyStats", "Cannot record accepted reading interval");
    }
  }
  pageShownAtMs = 0UL;
}

void EpubReaderActivity::recordForwardPagePaceSample(uint32_t seconds, const char* source) {
  if (paceSampleWarmupPending) {
    paceSampleWarmupPending = false;
    return;
  }

  if (seconds < MIN_READING_PACE_SAMPLE_SECONDS) {
    return;
  }

  const uint32_t maxReadingPaceSampleSeconds = SETTINGS.getReadingIdleTimeThresholdSeconds();
  if (seconds > maxReadingPaceSampleSeconds) {
    return;
  }

  if (sessionPaceSampleCount < UINT16_MAX && sessionPaceSampleSeconds <= UINT32_MAX - static_cast<uint32_t>(seconds)) {
    sessionPaceSampleSeconds += seconds;
    sessionPaceSampleCount++;
  }

  stats.recordForwardPageRead(seconds);
  const uint32_t paceMillis = ReadingPace::estimateMillis(sessionStartPaceMillis, sessionStartPaceSampleCount,
                                                          sessionPaceSampleSeconds, sessionPaceSampleCount);
  // Persist the same gradual estimate the status bar uses, including short sessions.
  if (paceMillis > 0) stats.setAverageForwardPageMillis(paceMillis);
  paceDirty = true;
}

bool EpubReaderActivity::getTimeLeftPaceSeconds(float& avgSeconds, const char*& source, uint16_t& sampleCount) const {
  const uint32_t millis = ReadingPace::estimateMillis(sessionStartPaceMillis, sessionStartPaceSampleCount,
                                                      sessionPaceSampleSeconds, sessionPaceSampleCount);
  avgSeconds = static_cast<float>(millis) / 1000.0f;
  sampleCount = sessionPaceSampleCount > 0 ? sessionPaceSampleCount : sessionStartPaceSampleCount;
  source = millis == 0 ? "none" : sessionPaceSampleCount == 0 ? "stored_pace" : "blended_session_pace";
  return millis > 0;
}

void EpubReaderActivity::refreshBookPageEstimate() {
  if (!epub || !section || activeFootnotePreview) return;
  const size_t previous = currentSpineIndex > 0 ? epub->getCumulativeSpineItemSize(currentSpineIndex - 1) : 0;
  const size_t cumulative = epub->getCumulativeSpineItemSize(currentSpineIndex);
  if (cumulative <= previous) return;
  bookPageEstimate.observe(currentSpineIndex, static_cast<uint32_t>(cumulative - previous),
                           section->estimatedTotalPages(), section->pageCount, section->currentPage,
                           !section->isBuilding() && !section->isPartial());
}

bool EpubReaderActivity::estimateRemainingTimeLeftPages(const bool bookEstimate, float& remainingPages) const {
  remainingPages = 0.0f;
  const int totalPages = section ? section->estimatedTotalPages() : 0;
  if (!epub || !section || totalPages == 0) {
    return false;
  }

  if (!bookEstimate) {
    int groupedCurrentPage = section->currentPage + 1;
    int groupedPageCount = totalPages;
    float groupedProgress = 0.0f;
    bool groupedEstimated = false;
    resolveChapterGroupPageProgress(groupedCurrentPage, groupedPageCount, groupedProgress, groupedEstimated);
    const int remainingChapterPages = groupedPageCount - groupedCurrentPage;
    if (remainingChapterPages <= 0) {
      return false;
    }
    remainingPages = static_cast<float>(remainingChapterPages);
  } else {
    const size_t bookSize = epub->getBookSize();
    if (bookSize == 0) {
      return false;
    }

    const size_t prevChapterSize = currentSpineIndex >= 1 ? epub->getCumulativeSpineItemSize(currentSpineIndex - 1) : 0;
    if (prevChapterSize >= bookSize) {
      return false;
    }
    if (currentSpineIndex == epub->getSpineItemsCount() - 1 && !section->isBuilding() && !section->isPartial()) {
      remainingPages = static_cast<float>(std::max(0, totalPages - section->currentPage));
    } else {
      remainingPages =
          bookPageEstimate.remainingPages(bookSize - prevChapterSize, section->currentPage, section->pageCount);
    }
  }

  return remainingPages > 0.0f;
}

void EpubReaderActivity::refreshStableTextProgress() {
  hasStableTextPosition = false;
  if (!epub || !section || activeFootnotePreview || section->currentPage < 0 || !epub->hasStablePageNumbers()) {
    pendingStableReadSeconds = 0;
    return;
  }
  uint32_t textLength = 0;
  const auto offset = section->getReferenceTextOffsetForPage(section->currentPage, textLength);
  hasStableTextPosition = offset && epub->resolveReferenceTextProgress(currentSpineIndex, *offset, textLength,
                                                                       stableTextPosition, stableTextTotal);
  stableTextSpine = currentSpineIndex;
  stableTextPage = section->currentPage;
  if (pendingStableReadSeconds > 0 && hasStableTextPosition && currentSpineIndex == pendingStableReadSpine &&
      section->currentPage == pendingStableReadPage) {
    stableReadingPace.record(pendingStableReadSeconds, stableTextPosition - pendingStableReadStart);
  }
  pendingStableReadSeconds = 0;
}

bool EpubReaderActivity::estimateTimeLeftSeconds(const bool bookEstimate, uint32_t& seconds) const {
  seconds = 0;
  // Both distance and pace use the manifest's source units. Incremental layout,
  // font size and the number of screenfuls in a chapter cannot change this ETA.
  if (bookEstimate && hasStableTextPosition && !activeFootnotePreview && section &&
      stableTextSpine == currentSpineIndex && stableTextPage == section->currentPage) {
    if (stableReadingPace.estimate(stableTextTotal - stableTextPosition, seconds)) {
      lastBookTimeLeftSeconds = seconds;
      return true;
    }
    // Reopening starts text-pace learning again. Keep the previous estimate
    // visible until it is ready instead of repeatedly showing Calculating.
    if (lastBookTimeLeftSeconds > 0) {
      seconds = lastBookTimeLeftSeconds;
      return true;
    }
  }
  float paceSeconds = 0;
  const char* paceSource = "none";
  uint16_t paceSampleCount = 0;
  float remainingPages = 0;
  if (getTimeLeftPaceSeconds(paceSeconds, paceSource, paceSampleCount) &&
      estimateRemainingTimeLeftPages(bookEstimate, remainingPages)) {
    const double estimate = static_cast<double>(remainingPages) * paceSeconds;
    seconds = estimate >= UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(estimate + 0.5);
  }
  if (bookEstimate) {
    if (seconds > 0)
      lastBookTimeLeftSeconds = seconds;
    else
      seconds = lastBookTimeLeftSeconds;
  }
  return seconds > 0;
}

bool EpubReaderActivity::formatTimeLeftLabel(char* buf, const size_t len, const bool bookEstimate) const {
  if (!buf || len == 0) {
    return false;
  }
  uint32_t seconds = 0;
  if (estimateTimeLeftSeconds(bookEstimate, seconds)) {
    formatCompactReadingDuration(seconds, buf, len);
    return true;
  }

  float paceSeconds = 0;
  const char* paceSource = "none";
  uint16_t paceSampleCount = 0;
  if ((bookEstimate && hasStableTextPosition) || !getTimeLeftPaceSeconds(paceSeconds, paceSource, paceSampleCount) ||
      (bookEstimate && bookPageEstimate.pagesPerByte() <= 0)) {
    float remainingPages = 0.0f;
    if (!estimateRemainingTimeLeftPages(bookEstimate, remainingPages) &&
        !(bookEstimate && section && section->pageCount > 0)) {
      return false;
    }
    snprintf(buf, len, "%s", tr(STR_TIME_LEFT_CALCULATING));
    return true;
  }

  return false;
}

void EpubReaderActivity::refreshCachedTimeLeftEstimate() {
  uint32_t seconds = 0;
  stats.estimatedTimeLeftSeconds = (!stats.isCompleted && estimateTimeLeftSeconds(true, seconds)) ? seconds : 0;
}

// The stats screen can edit dates/completion using a preview copy that includes
// current-session time, so keep live counters in memory and import only edits.
void EpubReaderActivity::applyBookStatsEditsFromDisk() {
  if (epub) importBookStatsEdits(stats, BookReadingStats::load(epub->getCachePath()));

  const GlobalReadingStats diskGlobalStats = GlobalReadingStats::load();
  globalStats.completedBooks = diskGlobalStats.completedBooks;
}

void EpubReaderActivity::handleBookStatsReturn(const bool returnToReaderMenu) {
  applyBookStatsEditsFromDisk();
  completionPromptShown = stats.isCompleted;
  if (stats.isCompleted && SETTINGS.moveFinishedToReadFolder && epub && !isInReadFolder(epub->getPath())) {
    pendingReadFolderMove = true;
  } else if (!stats.isCompleted) {
    pendingReadFolderMove = false;
  }
  resumeReadingPaceTimer("book_stats_return");
  if (returnToReaderMenu) {
    openReaderMenu();
  } else {
    requestUpdate();
  }
}

void EpubReaderActivity::initializeCompletionPromptTrigger() {
  completionTriggerSpineIndex = -1;
  completionTriggerSpineProgress = 1.0f;
  completionPromptQueued = false;
  completionPromptShown = stats.isCompleted;
  completionTriggerSeenBelow = false;
  completionTriggerCrossed = false;
  lastAtOrPastCompletionTrigger = false;

  if (!epub) {
    return;
  }

  const size_t bookSize = epub->getBookSize();
  const int spineCount = epub->getSpineItemsCount();
  if (bookSize == 0 || spineCount <= 0) {
    return;
  }

  int locationSpineIndex = 0;
  float locationSpineProgress = 0.0f;
  if (epub->resolveLocationPercentToSpineProgress(99, locationSpineIndex, locationSpineProgress)) {
    completionTriggerSpineIndex = locationSpineIndex;
    completionTriggerSpineProgress = locationSpineProgress;
    return;
  }

  size_t targetSize = (bookSize / 100) * 99 + (bookSize % 100) * 99 / 100;
  if (targetSize >= bookSize) {
    targetSize = bookSize - 1;
  }

  const int targetSpineIndex =
      findSpineForSize(spineCount, targetSize, [this](int index) { return epub->getCumulativeSpineItemSize(index); });
  const size_t prevCumulative = targetSpineIndex > 0 ? epub->getCumulativeSpineItemSize(targetSpineIndex - 1) : 0;

  const size_t cumulative = epub->getCumulativeSpineItemSize(targetSpineIndex);
  const size_t spineSize = (cumulative > prevCumulative) ? (cumulative - prevCumulative) : 0;

  completionTriggerSpineIndex = targetSpineIndex;
  completionTriggerSpineProgress =
      (spineSize == 0) ? 0.0f : static_cast<float>(targetSize - prevCumulative) / static_cast<float>(spineSize);

  if (completionTriggerSpineProgress < 0.0f) {
    completionTriggerSpineProgress = 0.0f;
  } else if (completionTriggerSpineProgress > 1.0f) {
    completionTriggerSpineProgress = 1.0f;
  }
}

bool EpubReaderActivity::isAtOrPastCompletionTrigger() const {
  const int totalPages = section ? section->estimatedTotalPages() : 0;
  if (!epub || !section || totalPages == 0 || completionTriggerSpineIndex < 0) {
    return false;
  }

  if (currentSpineIndex > completionTriggerSpineIndex) {
    return true;
  }
  if (currentSpineIndex < completionTriggerSpineIndex) {
    return false;
  }

  const float chapterProgress = static_cast<float>(section->currentPage) / static_cast<float>(totalPages);
  return chapterProgress >= completionTriggerSpineProgress;
}

bool EpubReaderActivity::shouldQueueCompletionPromptOnChapterExit() const {
  if (completionPromptShown || completionPromptQueued || stats.isCompleted || activeFootnotePreview ||
      !pendingFootnotePreviewAnchor.empty() || !completionTriggerCrossed || !epub || !section ||
      section->pageCount == 0 || completionTriggerSpineIndex < 0 || section->isBuilding() || section->isPartial()) {
    return false;
  }

  if (currentSpineIndex != completionTriggerSpineIndex) {
    return false;
  }

  return section->currentPage >= section->pageCount - 1;
}

void EpubReaderActivity::queueCompletionPromptIfNeeded() {
  if (completionPromptShown || completionPromptQueued || stats.isCompleted || activeFootnotePreview ||
      !pendingFootnotePreviewAnchor.empty()) {
    return;
  }

  const bool atOrPastTrigger = isAtOrPastCompletionTrigger();

  if (!atOrPastTrigger) {
    completionTriggerSeenBelow = true;
  }

  if (completionTriggerSeenBelow && !lastAtOrPastCompletionTrigger && atOrPastTrigger) {
    completionTriggerCrossed = true;
  }

  lastAtOrPastCompletionTrigger = atOrPastTrigger;
}

void EpubReaderActivity::captureGlobalReaderSettings() {
  captureReaderSettings(globalReaderSettingsBeforeBook);
  restoreGlobalReaderSettingsOnExit = true;
}

void EpubReaderActivity::restoreGlobalReaderSettings() {
  if (!restoreGlobalReaderSettingsOnExit) {
    return;
  }
  // Home/sleep can discard the stack without the Settings result callback.
  // SETTINGS already contains the edited globals while the book is suspended.
  if (bookReaderSettingsSuspendedForGlobalEdit) {
    captureReaderSettings(globalReaderSettingsBeforeBook);
    bookReaderSettingsSuspendedForGlobalEdit = false;
  }
  applyReaderSettings(globalReaderSettingsBeforeBook);
  restoreGlobalReaderSettingsOnExit = false;
}

void EpubReaderActivity::loadBookReaderSettings() {
  bookHasCustomReaderSettings = false;
  bookHasAutoPageTurnInterval = false;
  lastAutoPageTurnIntervalSeconds = DEFAULT_AUTO_PAGE_TURN_INTERVAL_S;

  if (!epub) {
    return;
  }

  const auto& data = initialBookReaderSettings;
  bookHasCustomReaderSettings = data.hasCustomReaderSettings;
  bookHasAutoPageTurnInterval = data.hasAutoPageTurnInterval;
  bookHasRenderModeOverride = data.hasRenderModeOverride;
  lastAutoPageTurnIntervalSeconds =
      data.hasAutoPageTurnInterval ? data.autoPageTurnSeconds : DEFAULT_AUTO_PAGE_TURN_INTERVAL_S;
  if (data.hasCustomReaderSettings) {
    applyReaderSettings(data.readerSettings);
  }
  if (data.hasSafeModeOverride) {
    applySafeModeReaderSettings();
  }
  SETTINGS.epubRenderMode = data.hasRenderModeOverride ? normalizeRenderModeRaw(data.renderMode)
                                                       : static_cast<uint8_t>(EpubRenderMode::CrossDinkDefault);
  captureReaderSettings(initialBookReaderSettings.readerSettings);
}

void EpubReaderActivity::saveCurrentBookReaderSettings() {
  if (!epub) {
    return;
  }

  ReaderSettingsSnapshot currentSettings;
  captureReaderSettings(currentSettings);
  const uint32_t editedMask = changedReaderSettingsMask(currentSettings, initialBookReaderSettings.readerSettings);
  const bool renderModeEdited =
      currentSettings.epubRenderMode != initialBookReaderSettings.readerSettings.epubRenderMode;
  if (editedMask == 0 && !renderModeEdited) {
    return;
  }

  if (section && section->isBuilding()) {
    // The incremental parser and section writer keep SD handles open. Release
    // them before reader_settings.bin is read/written; the build reopens both
    // lazily on its next chunk.
    section->releaseBuildFile();
  }

  BookReaderSettingsData data = loadBookReaderSettingsFile(epub->getCachePath());
  const bool keepSafeMode = initialBookReaderSettings.hasSafeModeOverride &&
                            (editedMask & SAFE_MODE_SETTING_OVERRIDES) == 0 && !renderModeEdited;
  const uint32_t priorMask = data.readerSettingsOverrideMask;
  const ReaderSettingsSnapshot priorSettings = data.readerSettings;
  if (initialBookReaderSettings.hasSafeModeOverride && !keepSafeMode) {
    // Leaving Safe Mode restores its other temporary values from this book's
    // saved choices, or from global settings when the book does not own them.
    for (size_t i = 0; i < READER_SETTING_FIELDS.size(); ++i) {
      const uint32_t bit = 1U << i;
      if ((SAFE_MODE_SETTING_OVERRIDES & bit) && !(editedMask & bit)) {
        const auto field = READER_SETTING_FIELDS[i];
        currentSettings.*field = (priorMask & bit) ? priorSettings.*field : globalReaderSettingsBeforeBook.*field;
      }
    }
    SETTINGS.embeddedStyle = currentSettings.embeddedStyle;
    SETTINGS.focusReadingEnabled = currentSettings.focusReadingEnabled;
    SETTINGS.guideReadingEnabled = currentSettings.guideReadingEnabled;
  }
  data.readerSettings = currentSettings;
  data.readerSettingsOverrideMask =
      (priorMask & ~editedMask) |
      (changedReaderSettingsMask(currentSettings, globalReaderSettingsBeforeBook) & editedMask);
  if (keepSafeMode) {
    // Save the underlying choices, not Safe Mode's temporary values.
    applyReaderSettingsOverrides(data.readerSettings, priorSettings, priorMask & SAFE_MODE_SETTING_OVERRIDES);
  }
  data.hasCustomReaderSettings = data.readerSettingsOverrideMask != 0;
  data.hasSafeModeOverride = keepSafeMode;
  data.hasAutoPageTurnInterval = bookHasAutoPageTurnInterval;
  data.autoPageTurnSeconds = lastAutoPageTurnIntervalSeconds;
  data.hasRenderModeOverride = currentSettings.epubRenderMode != static_cast<uint8_t>(EpubRenderMode::CrossDinkDefault);
  data.renderMode = currentSettings.epubRenderMode;
  if (!saveBookReaderSettingsFile(epub->getCachePath(), data)) return;

  bookHasCustomReaderSettings = data.hasCustomReaderSettings;
  bookHasRenderModeOverride = data.hasRenderModeOverride;
  initialBookReaderSettings.hasAutoPageTurnInterval = bookHasAutoPageTurnInterval;
  initialBookReaderSettings.autoPageTurnSeconds = lastAutoPageTurnIntervalSeconds;
  initialBookReaderSettings.hasCustomReaderSettings = data.hasCustomReaderSettings;
  initialBookReaderSettings.readerSettingsOverrideMask = data.readerSettingsOverrideMask;
  initialBookReaderSettings.hasSafeModeOverride = data.hasSafeModeOverride;
  initialBookReaderSettings.hasRenderModeOverride = data.hasRenderModeOverride;
  initialBookReaderSettings.renderMode = data.renderMode;
  initialBookReaderSettings.readerSettings = currentSettings;
}

void EpubReaderActivity::saveDictionaryFontForBook(const char* familyName, const uint8_t pointSize) {
  if (!epub) return;

  if (section && section->isBuilding()) {
    section->releaseBuildFile();
  }

  BookReaderSettingsData data = loadBookReaderSettingsFile(epub->getCachePath());
  if (familyName && familyName[0] != '\0') {
    std::strncpy(data.dictionarySdFontFamilyName, familyName, sizeof(data.dictionarySdFontFamilyName) - 1);
    data.dictionarySdFontFamilyName[sizeof(data.dictionarySdFontFamilyName) - 1] = '\0';
    data.hasDictionaryFontOverride = true;
  } else {
    data.dictionarySdFontFamilyName[0] = '\0';
    data.hasDictionaryFontOverride = false;
    data.dictionaryFontPointSize = 0;
  }
  if (data.hasDictionaryFontOverride) data.dictionaryFontPointSize = pointSize;
  saveBookReaderSettingsFile(epub->getCachePath(), data);
}

void EpubReaderActivity::persistReaderSdFontSettings() {
  const uint32_t mask = initialBookReaderSettings.readerSettingsOverrideMask;
  bool globalChanged = false;
  if (!(mask & (1U << 1)) && globalReaderSettingsBeforeBook.readerFontPointSize != SETTINGS.readerFontPointSize) {
    globalReaderSettingsBeforeBook.readerFontPointSize = SETTINGS.readerFontPointSize;
    globalChanged = true;
  }
  if (!(mask & SD_FONT_FAMILY_OVERRIDE) &&
      std::strcmp(globalReaderSettingsBeforeBook.sdFontFamilyName, SETTINGS.sdFontFamilyName) != 0) {
    std::strncpy(globalReaderSettingsBeforeBook.sdFontFamilyName, SETTINGS.sdFontFamilyName,
                 sizeof(globalReaderSettingsBeforeBook.sdFontFamilyName) - 1);
    globalReaderSettingsBeforeBook.sdFontFamilyName[sizeof(globalReaderSettingsBeforeBook.sdFontFamilyName) - 1] = '\0';
    globalChanged = true;
  }
  if (globalChanged && !saveGlobalSettingsPreservingBookOverrides()) return;
  if (mask & READER_FONT_OVERRIDES) {
    saveCurrentBookReaderSettings();
  } else if (globalChanged) {
    captureReaderSettings(initialBookReaderSettings.readerSettings);
  }
}

bool EpubReaderActivity::saveGlobalSettingsPreservingBookOverrides() {
  if (!restoreGlobalReaderSettingsOnExit || bookReaderSettingsSuspendedForGlobalEdit) {
    return SETTINGS.saveToFile();
  }

  ReaderSettingsSnapshot activeReaderSettings;
  captureReaderSettings(activeReaderSettings);
  applyReaderSettings(globalReaderSettingsBeforeBook);
  const bool saved = SETTINGS.saveToFile();
  applyReaderSettings(activeReaderSettings);
  return saved;
}

bool EpubReaderActivity::beginGlobalSettingsEdit() {
  if (bookReaderSettingsSuspendedForGlobalEdit || !restoreGlobalReaderSettingsOnExit) {
    return false;
  }
  captureReaderSettings(suspendedBookReaderSettings);
  applyReaderSettings(globalReaderSettingsBeforeBook);
  bookReaderSettingsSuspendedForGlobalEdit = true;
  return true;
}

void EpubReaderActivity::endGlobalSettingsEdit() {
  // Locked first: a render between the join and the reload would start new
  // workers on the fonts about to be unloaded.
  RenderLock lock(*this);
  uint32_t effectiveChanges = 0;
  const bool restoreBookFont = bookReaderSettingsSuspendedForGlobalEdit;
  if (restoreBookFont) {
    waitDrawAhead(/*publish=*/false);
    // Global Settings is editing SETTINGS while the book-specific reader values
    // are suspended. Retain every edited reader default before restoring this
    // book, otherwise the stale snapshot is written back on a later save or
    // when the reader exits.
    captureReaderSettings(globalReaderSettingsBeforeBook);
    // Only fields this book actually owns need the pre-edit snapshot restored,
    // so its own look survives an unrelated global edit. A book that just
    // inherits the global font has nothing of its own to protect there, and
    // restoring the whole snapshot would revert the edit the user just made
    // for the rest of this reading session. Render mode is tracked separately
    // (a build fallback can set it without hasCustomReaderSettings), so it is
    // restored on its own whenever this book owns it.
    ReaderSettingsSnapshot effectiveSettings = globalReaderSettingsBeforeBook;
    applyReaderSettingsOverrides(effectiveSettings, suspendedBookReaderSettings,
                                 initialBookReaderSettings.readerSettingsOverrideMask);
    applyReaderSettings(effectiveSettings);
    if (initialBookReaderSettings.hasSafeModeOverride) {
      applySafeModeReaderSettings();
    }
    if (bookHasRenderModeOverride) {
      SETTINGS.epubRenderMode = normalizeRenderModeRaw(suspendedBookReaderSettings.epubRenderMode);
    }
    captureReaderSettings(initialBookReaderSettings.readerSettings);
    effectiveChanges = changedReaderSettingsMask(initialBookReaderSettings.readerSettings, suspendedBookReaderSettings);
    bookReaderSettingsSuspendedForGlobalEdit = false;
  }

  // The global font picker may have unloaded this book's SD font even when
  // its override kept the effective font setting unchanged.
  if (restoreBookFont) {
    ensureReaderSdFontLoaded(renderer, epub.get());
    workerLaneMissFontId = 0;
  }
  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
  const ReaderViewportLayout layout = computeReaderViewportLayout(
      renderer, automaticPageTurnActive, activeFootnotePreview || !pendingFootnotePreviewAnchor.empty());
  // Reflow only when this book's effective layout changed. Its per-book fields
  // stay protected, while inherited global fields and status-bar space update.
  if (section && ((effectiveChanges & READER_LAYOUT_SETTING_OVERRIDES) || layout.viewportWidth != buildViewportWidth ||
                  layout.viewportHeight != buildViewportHeight)) {
    prepareCurrentSectionForRelayout();
    section.reset();
  }
}

void EpubReaderActivity::saveReaderOptionsForBook(void* ctx) {
  if (!ctx) {
    return;
  }
  static_cast<EpubReaderActivity*>(ctx)->saveCurrentBookReaderSettings();
}

void EpubReaderActivity::saveDictionaryFontForBookReader(void* ctx, const char* familyName, const uint8_t pointSize) {
  if (!ctx) return;
  static_cast<EpubReaderActivity*>(ctx)->saveDictionaryFontForBook(familyName, pointSize);
}

void EpubReaderActivity::persistReaderSdFontSettingsForBook(void* ctx) {
  if (!ctx) return;
  static_cast<EpubReaderActivity*>(ctx)->persistReaderSdFontSettings();
}

void EpubReaderActivity::saveGlobalSettingsForBookReader(void* ctx) {
  if (!ctx) {
    return;
  }
  static_cast<EpubReaderActivity*>(ctx)->saveGlobalSettingsPreservingBookOverrides();
}

void EpubReaderActivity::beginGlobalSettingsEditForBookReader(void* ctx) {
  if (!ctx) {
    return;
  }
  static_cast<EpubReaderActivity*>(ctx)->beginGlobalSettingsEdit();
}

void EpubReaderActivity::endGlobalSettingsEditForBookReader(void* ctx) {
  if (!ctx) {
    return;
  }
  static_cast<EpubReaderActivity*>(ctx)->endGlobalSettingsEdit();
}

bool EpubReaderActivity::usesMenuButtonOrientation() const {
  return quickActionsPopup.isActive() || (epub && currentSpineIndex >= epub->getSpineItemsCount() &&
                                          endOfBookMenuActive.load(std::memory_order_relaxed));
}

void EpubReaderActivity::onEnter() {
  Activity::onEnter();
  showOpeningFeedback();
  pageLoadRetryCount = 0;
  sectionCacheRepair.reset();
  touchReaderDrawerState = initialReaderDrawerState(mappedInput.hasTouchHardware());

  MemoryBudget::logEpubHeapPools("reader enter");
  dictionaryRegistry.markDirty();  // the drawer scans dictionaries once per reading session

  // epub is a required collaborator: ReaderActivity dereferences it before handing it
  // over, and onExit() unconditionally tears down the setup below. Returning early here
  // instead would leave reader mode and the bookmark/clipping stores unbalanced.
  captureGlobalReaderSettings();
  epub->setupCacheDir();
  progressSaveDebouncer.setShadowed(ReaderProgressShadow::bind(ReaderProgressShadow::Kind::Epub, epub->getCachePath()));
  // The loan waits out any refresh still running (Home's Ghost busters), so take
  // it only when the index is still to be built, not on every cached open.
  if (epub->optimizerImageIndexPending()) {
    GfxRenderer::FrameBufferLoan loan(renderer);
    epub->ensureOptimizerImageIndex();
  }
  showOpeningFeedback();
  loadBookReaderSettings();
  sdFontSystem.setSettingsPersistenceCallback(persistReaderSdFontSettingsForBook, this);
  readerFontLoadPending = true;
  if (!drawAheadMutex) drawAheadMutex = xSemaphoreCreateMutex();
  if (!drawAhead.done) drawAhead.done = xSemaphoreCreateBinary();
  if (!homeThumbWorker.done) homeThumbWorker.done = xSemaphoreCreateBinary();
  homeThumbWorker.attempted = false;
  if (!imageCacheWorker.done) imageCacheWorker.done = xSemaphoreCreateBinary();
  if (!buildWorker.done) buildWorker.done = xSemaphoreCreateBinary();
  showOpeningFeedback();
  ImageBlock::clearSessionRenderFailures();
  ImageBlock::setExtractor(
      epub.get(),
      [](void* context, const char* source, const char* destination) {
        return static_cast<Epub*>(context)->extractItemToFile(source, destination);
      },
      [](void* context, const char* source, const int width, const int height, const char* destination) {
        return static_cast<Epub*>(context)->seedOptimizerImageCache(source, width, height, destination);
      },
      [](void* context, const char* source, size_t& size) {
        return static_cast<Epub*>(context)->readItemToPsram(source, size);
      });

  // Configure screen orientation based on settings
  // NOTE: This affects layout math and must be applied before any render calls.
  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);

  // Activate reader-specific front button mapping (if configured).
  mappedInput.setReaderMode(true);

  // Per-book stores, progress and stats, up to the first update request.
  const uint32_t storesStartMs = millis();
  BOOKMARKS.loadForBook(epub->getPath(), epub->getTitle(), epub->getAuthor(), "epub");
  CLIPPINGS.loadForBook(epub->getPath(), epub->getTitle(), epub->getAuthor(), "epub");
  const uint32_t marksMs = millis() - storesStartMs;
  showOpeningFeedback();

  uint16_t restartPageBuildSpine = UINT16_MAX;
  uint16_t restartPageBuildTarget = 0;
  bool resumeAutoPageTurnAfterRestart = false;
  const bool resumePageBuildAfterRestart = consumeSilentRestartReaderPageBuild(
      epub->getPath(), restartPageBuildSpine, restartPageBuildTarget, resumeAutoPageTurnAfterRestart);

  bool progressLoaded = false;
  if (APP_STATE.pendingBookmarkSpine != UINT16_MAX && APP_STATE.pendingBookmarkProgress >= 0.0f) {
    // Resume from a bookmark selected on the Home screen
    currentSpineIndex = APP_STATE.pendingBookmarkSpine;
    pendingSpineProgress = APP_STATE.pendingBookmarkProgress;
    pendingParagraphIndex = APP_STATE.pendingBookmarkParagraphIndex;
    pendingClippingIndex = APP_STATE.pendingClippingIndex;
    pendingPercentJump = true;
    cachedSpineIndex = currentSpineIndex;

    // Clear the pending jump
    APP_STATE.pendingBookmarkSpine = UINT16_MAX;
    APP_STATE.pendingBookmarkProgress = -1.0f;
    APP_STATE.pendingBookmarkParagraphIndex = UINT16_MAX;
    APP_STATE.pendingClippingIndex = UINT16_MAX;
    APP_STATE.saveToFile();
  } else {
    EpubReaderUtils::Progress progress;
    if (EpubReaderUtils::loadProgress(*epub, progress)) {
      progressLoaded = true;
      currentSpineIndex = progress.spineIndex;
      nextPageNumber = progress.pageNumber;
      cachedSpineIndex = currentSpineIndex;
      if (progress.hasPageCount) {
        cachedChapterPageNumber = progress.pageNumber;
        cachedChapterTotalPageCount = progress.pageCount;
      }
      if (progress.hasVisibleTextOffset) {
        cachedVisibleTextOffset = progress.visibleTextOffset;
        // A content position may come from another device whose page count does not
        // match this layout.  Let the section builder resolve it before showing a page.
        pendingRelayoutReposition = true;
      }
    }
  }
  // Only a first open follows the guide; a saved position in spine 0 is intentional.
  if (!progressLoaded && currentSpineIndex == 0 && !pendingPercentJump) {
    int textSpineIndex = epub->getSpineIndexForTextReference();
    if (textSpineIndex != 0) {
      currentSpineIndex = textSpineIndex;
    }
  }

  if (resumePageBuildAfterRestart) {
    if (static_cast<int>(restartPageBuildSpine) < epub->getSpineItemsCount()) {
      currentSpineIndex = restartPageBuildSpine;
      nextPageNumber = restartPageBuildTarget;
      cachedSpineIndex = currentSpineIndex;
      pendingPageJump = restartPageBuildTarget;
      pendingPercentJump = false;
      pendingParagraphIndex = UINT16_MAX;
      pendingClippingIndex = UINT16_MAX;
      lowMemoryPartialRestartAttempted = true;
      LOG_INF("ERS", "Resuming low-memory partial build after silent restart: spine=%u target=%u",
              restartPageBuildSpine, restartPageBuildTarget);
      if (resumeAutoPageTurnAfterRestart) {
        const uint16_t seconds = getAutoPageTurnIntervalSeconds();
        lastPageTurnTime = millis();
        pageTurnDuration = static_cast<unsigned long>(seconds) * 1000UL;
        automaticPageTurnActive = true;
        LOG_INF("ERS", "Restored Auto Page Turn after silent restart: interval=%u", seconds);
      }
    } else {
      LOG_ERR("ERS", "Ignoring invalid low-memory partial restart target: spine=%u target=%u", restartPageBuildSpine,
              restartPageBuildTarget);
    }
  }

  // Look up a position a bulk sync kept, before the first page renders: a
  // binary-matching id may need the book's bytes, and the render task must not
  // be reading the EPUB meanwhile. Nothing kept costs one failed file open.
  {
    KeptPosition::Offer offer;
    if (KeptPosition::find(epub->getPath(), offer)) {
      keptOffer = makeUniqueNoThrow<KeptPosition::Offer>(std::move(offer));
      if (!keptOffer) LOG_ERR("ERS", "OOM: kept position offer");
    }
  }

  loadLinkStack();
  // cppcheck-suppress unreadVariable ; read only by LOG_DBG, compiled out in release
  const uint32_t positionMs = millis() - storesStartMs - marksMs;

  // Load reading stats and record session start time.
  // Session count and reading time are committed on exit once thresholds are met.
  // Held exit stats are read from RAM here and written once the first page is
  // up (loop()), so this session's saves still supersede them.
  stats = BookReadingStats::load(epub->getCachePath());
  lastBookTimeLeftSeconds = stats.isCompleted ? 0 : stats.estimatedTimeLeftSeconds;
  sessionStartPaceMillis = stats.averageForwardPageMillis();
  sessionStartPaceSampleCount = stats.paceSampleCount;
  bookStatsEnabled = BookStatsTracking::isBookEnabled(epub->getCachePath());
  statsTrackingActive = SETTINGS.shouldTrackReadingStats() && bookStatsEnabled;
  paceDirty = false;
  pendingStatsCommit = false;
#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 2
  const uint32_t cumulativeAvgSeconds =
      stats.totalPagesTurned > 0 ? stats.totalReadingSeconds / stats.totalPagesTurned : 0;
  LOG_DBG("ERS",
          "Reading stats loaded: totalReadingSeconds=%lu totalPagesTurned=%lu avg=%u samples=%u cumulativeAvg=%lu",
          static_cast<unsigned long>(stats.totalReadingSeconds), static_cast<unsigned long>(stats.totalPagesTurned),
          stats.avgSecondsPerForwardPage, stats.paceSampleCount, static_cast<unsigned long>(cumulativeAvgSeconds));
#endif
  armReadingPaceWarmup("reader_open");
  sessionReadingSeconds = 0;
  dailyReadingSession.reset();
  readingSessionDates.reset();

  initializeCompletionPromptTrigger();

  globalStats = GlobalReadingStats::load();  // onExit() queues it, even before the first loop()

  // Save current epub as last opened epub (a held write; a low-memory restart
  // during the first render reboots into it).
  APP_STATE.openEpubPath = epub->getPath();
  APP_STATE.saveToFile();

  // Recent books and the sync pull wait until the first page reaches the panel, so
  // their SD work does not hold up its render. The render task owns the position from
  // here, so the pull takes a copy of the one the book opened at.
  const bool openedAtSavedPage =
      currentSpineIndex == cachedSpineIndex && !pendingPercentJump && !resumePageBuildAfterRestart;
  openTail = {true, currentSpineIndex, nextPageNumber, cachedChapterTotalPageCount,
              openedAtSavedPage ? cachedVisibleTextOffset : std::nullopt};
  LOG_DBG("ERS", "open stores: marks=%lu position=%lu stats=%lu", static_cast<unsigned long>(marksMs),
          static_cast<unsigned long>(positionMs),
          static_cast<unsigned long>(millis() - storesStartMs - marksMs - positionMs));
  PerfLog::bookOpenStage("stores", millis() - storesStartMs);

  showOpeningFeedback();
  // Trigger first update
  requestUpdate();
}

void EpubReaderActivity::finishOpenTail() {
  if (!openTail.pending || !epub) return;
  openTail.pending = false;
  // cppcheck-suppress unreadVariable ; read only by LOG_DBG, compiled out in release
  const uint32_t startMs = millis();
  const RecentBook::CoverState coverState =
      epub->hasCoverImage() ? RecentBook::CoverState::Unknown : RecentBook::CoverState::Missing;
  if (!skipRecentBookUpdateOnEntry) {
    RECENT_BOOKS.addOrUpdateBook(epub->getPath(), epub->getTitle(), epub->getAuthor(),
                                 coverState == RecentBook::CoverState::Missing ? "" : epub->getThumbBmpPath(),
                                 coverState);
  }
  kosync_auto::queuePull(epub->getPath(), openTail.spineIndex, openTail.pageNumber, openTail.pageCount,
                         openTail.textOffset);
  LOG_DBG("ERS", "open tail in first loop: %lu ms", static_cast<unsigned long>(millis() - startMs));
}

void EpubReaderActivity::onExit() {
  finishOpenTail();  // closed before the first loop()
  renderer.setSmoothGray(false);
  renderer.setInvertedTextGray(false);
  joinBuildWorker(/*stop=*/true);
  if (exitingForSleep) {
    // A chapter with little HTML left is committed whole, so the wake opens a finished
    // cache instead of rebuilding a partial. No loans: the sleep screen may be in the buffer.
    GfxRenderer::FrameBufferLoanBlock noLoans;
    for (Section* s : {section.get(), nextSection.get()}) {
      if (s) s->finishBuildIfNearlyDone(SLEEP_FINISH_BUILD_MAX_BYTES);
    }
  }
  if (buildWorker.done) vSemaphoreDelete(buildWorker.done);
  buildWorker.done = nullptr;
  waitDrawAhead(/*publish=*/false);
  // Not cancelled: at most two thumbs remain, and Home would make them anyway.
  waitHomeThumbWorker();
  if (homeThumbWorker.done) vSemaphoreDelete(homeThumbWorker.done);
  homeThumbWorker.done = nullptr;
  joinImageCacheWorker(/*cancel=*/true);
  if (imageCacheWorker.done) vSemaphoreDelete(imageCacheWorker.done);
  imageCacheWorker.done = nullptr;
  imageCacheWorker.renderer.reset();
  imageCacheWorker.frame.reset();
  sdFontSystem.setContentSizeScales({512, 192});
  sdFontSystem.setSettingsPersistenceCallback(nullptr, nullptr);
  // Drop the scalable-family catalog retained during reading. The active font
  // and its PSRAM face lifetime remain managed by SdCardFontSystem.
  sdFontSystem.releaseRegistry();
  clearPendingManualPageTurns(/*requestRecoveryRedraw=*/false, "exit");
  mappedInput.setReaderTouchscreenOverride(false);

  if (drawAhead.done) vSemaphoreDelete(drawAhead.done);
  drawAhead.done = nullptr;
  if (drawAheadMutex) vSemaphoreDelete(drawAheadMutex);
  drawAheadMutex = nullptr;
  drawAhead.fontCache.reset();
  if (drawAhead.decompressor) drawAhead.decompressor->deinit();
  drawAhead.decompressor.reset();
  drawAhead.renderer.reset();

  // The image callbacks hold the Epub as a raw context pointer.
  ImageBlock::setExtractor(nullptr, nullptr, nullptr);
  releaseGrayscaleStripScratch(true);
  ImageBlock::releaseSessionPixelCache();

  // SD-font caches live in the renderer singleton and can fragment the Home heap.
  // Release every rebuildable cache, including fonts used before the current one.
  if (auto* fontCache = renderer.getFontCacheManager()) {
    fontCache->releaseSdFontCaches();
  }
  MemoryBudget::logEpubHeapPools("reader exit after caches");
  Activity::onExit();

  // Deactivate reader-specific front button mapping.
  mappedInput.setReaderMode(false);

  // A followed link resumes at the last page read; a footnote preview at its
  // origin. The exit position is held until the next flush point (HeldWrites
  // carries it across resets).
  const bool progressFlushed = saveReadingProgress(/*hold=*/true);
  if (!progressFlushed) {
    LOG_ERR("ERS", "Failed to flush debounced reader progress on exit");
  }
  ReaderProgressShadow::unbind(progressFlushed);
  pluginEvents.exit(getCurrentBookPath(), getScreenshotInfo().progressPercent);

  // Reset orientation back to portrait for the rest of the UI
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);

  APP_STATE.setReaderActivityLoadCount(0);

  ReaderExitSave::flushStats();  // a close before the first page: older stats land first
  syncStatsTrackingState();
  commitReadingStatsSession();
  if (epub) {
    const uint32_t previousEstimate = stats.estimatedTimeLeftSeconds;
    refreshCachedTimeLeftEstimate();
    const bool saveStats =
        statsTrackingActive || paceDirty || pendingStatsCommit || stats.estimatedTimeLeftSeconds != previousEstimate;
    // Written at the next flush point; a finished-book move below needs them on SD first.
    // Reading moved the position and/or the stats: queue the book for the next sync push.
    const uint8_t syncBits = (progressSavedThisSession ? SyncPending::PROGRESS_BIT : uint8_t{0}) |
                             (saveStats ? SyncPending::STATS_BIT : uint8_t{0});
    ReaderExitSave::queue(epub->getCachePath(), saveStats ? &stats : nullptr,
                          statsTrackingActive || pendingStatsCommit ? &globalStats : nullptr, epub->getPath(),
                          syncBits);
  } else {
    ReaderExitSave::queue({}, nullptr, nullptr);  // APP_STATE only
  }

  // Home reads this lightweight value instead of opening the EPUB. Written once
  // here rather than on every debounced save; a crash mid-session leaves it stale
  // until the next reader exit.
  if (epub && lastSavedSpineIndex >= 0) {
    RecentBookProgress::saveCachedEpubPercent(*epub, lastSavedSpineIndex, lastSavedPage, lastSavedPageCount,
                                              /*hold=*/true);
  }

  BOOKMARKS.unload();
  CLIPPINGS.unload();
#if CROSSDINK_SCALABLE_FONTS
  bookFontSystem.close();
#endif
  section.reset();
  if (epub && !saveLinkStack()) {
    LOG_ERR("ERS", "Failed to save link return stack on exit");
  }

  std::string syncPath = epub ? epub->getPath() : std::string();
  EpubReaderUtils::Progress exitSaved;  // the position just saved above
  const bool hasExitSaved = epub && EpubReaderUtils::loadProgress(*epub, exitSaved, "KOSync");
  if (pendingReadFolderMove && epub) {
    const std::string srcPath = epub->getPath();
    const std::string oldCachePath = epub->getCachePath();
    const std::string title = epub->getTitle();
    const std::string author = epub->getAuthor();
    const std::string dstPath = BookMoveUtils::buildReadFolderDestination(srcPath);
    ReaderExitSave::flush();
    epub.reset();  // release the Epub (and any open handles) before renaming on the SD card
    moveFinishedBookToReadFolder(srcPath, dstPath, oldCachePath, title, author);
    if (Storage.exists(dstPath.c_str())) syncPath = dstPath;
  } else {
    epub.reset();
  }
  if (!syncPath.empty()) kosync_auto::queue(syncPath, hasExitSaved ? &exitSaved : nullptr);

  restoreGlobalReaderSettings();
}

void EpubReaderActivity::openReaderMenu() {
  clearPendingManualPageTurns(true, "menu");
  int chapterPage = 0;
  int chapterPageCount = 0;
  bool chapterPageCountEstimated = false;
  int totalPages = 0;
  float bookProgress = 0.0f;
  uint16_t bmSpine;
  float bmProgress = 0.0f;
  int bookmarkPageCount = 1;
  uint32_t stableCurrentPage = 0;
  uint32_t stablePageCount = 0;
  bool isBookCompleted;
  bool previewActive = false;
  // Only the button menu has a book header to show it in.
  const bool showChapterTitle = !mappedInput.hasTouchHardware();
  std::string chapterTitle;
  {
    // Serialize EPUB metadata/file access with the render task.
    RenderLock lock(*this);
    previewActive = activeFootnotePreview;
    totalPages = section ? section->estimatedTotalPages() : 0;
    chapterPageCount = totalPages;
    chapterPage = section ? section->currentPage + 1 : 0;
    chapterPageCountEstimated = section && (section->isBuilding() || section->isPartial());
    if (section && !previewActive) {
      float chapterProgress = 0.0f;
      resolveChapterGroupPageProgress(chapterPage, chapterPageCount, chapterProgress, chapterPageCountEstimated);
    }
    bmSpine = static_cast<uint16_t>(currentSpineIndex);
    bmProgress = (section && totalPages > 0) ? static_cast<float>(section->currentPage) / totalPages : 0.0f;
    bookmarkPageCount = totalPages > 0 ? totalPages : 1;
    const float sectionProgress =
        (section && totalPages > 0) ? static_cast<float>(section->currentPage) / totalPages : 0.0f;
    if (!previewActive && epub) {
      stablePageCount = epub->getReferencePageCount();
      stableCurrentPage = stablePageCount > 0 ? 1 : 0;
      uint32_t resolvedPageCount = 0;
      epub->resolveReferencePage(currentSpineIndex, sectionProgress, stableCurrentPage, resolvedPageCount);
    }
    isBookCompleted = stats.isCompleted;
    bookProgress = getCurrentBookProgressPercent();
    if (showChapterTitle && !previewActive) chapterTitle = currentChapterTitle();
  }
  pauseReadingPaceTimer("reader_menu");
  const BookReaderSettingsData bookSettings = loadBookReaderSettingsFile(epub->getCachePath());
  std::unique_ptr<EpubReaderPreviewModel> buttonPreviewModel;
#if CROSSDINK_APP_READER_SAMPLE_PREVIEW
  // Owned for the menu lifetime: too large for the task stack, but under 3 KiB
  // instead of a captured book page plus its larger preview model.
  buttonPreviewModel = makeUniqueNoThrow<EpubReaderPreviewModel>();
  if (!buttonPreviewModel || !buttonPreviewModel->captureParagraph(READER_PREVIEW_PARAGRAPH)) {
    LOG_ERR("ERDM", "Could not prepare sample reader preview");
    buttonPreviewModel.reset();
  }
#endif
  auto menuActivity = makeUniqueNoThrow<EpubReaderDrawerActivity>(
      renderer, mappedInput, epub,
#if CROSSDINK_APP_CAP_TOUCH
      touchReaderPreviewModel.get(),
#else
      nullptr,
#endif
      bookProgress, static_cast<uint32_t>(chapterPage), static_cast<uint32_t>(chapterPageCount),
      chapterPageCountEstimated, !previewActive && !currentPageFootnotes.empty(),
      !previewActive && Dictionary::exists(epub->getCachePath().c_str()), !BOOKMARKS.getBookmarks().empty(),
      CLIPPINGS.hasClippings(), !previewActive && BOOKMARKS.hasBookmarkForPage(bmSpine, bmProgress, bookmarkPageCount),
      isBookCompleted,
      (SETTINGS.topReaderStatusBar.contains(ReaderStatusBarItem::TimeLeftBook) ||
       SETTINGS.topReaderStatusBar.contains(ReaderStatusBarItem::TimeLeftChapter) ||
       SETTINGS.bottomReaderStatusBar.contains(ReaderStatusBarItem::TimeLeftBook) ||
       SETTINGS.bottomReaderStatusBar.contains(ReaderStatusBarItem::TimeLeftChapter)),
      SETTINGS.shouldTrackReadingStats(), bookStatsEnabled, stableCurrentPage, stablePageCount,
      getAutoPageTurnIntervalSeconds(), automaticPageTurnActive, saveReaderOptionsForBook, this,
      saveGlobalSettingsForBookReader, this, beginGlobalSettingsEditForBookReader, this,
      endGlobalSettingsEditForBookReader, this, bookSettings.dictionarySdFontFamilyName,
      bookSettings.dictionaryFontPointSize, bookSettings.hasDictionaryFontOverride, saveDictionaryFontForBookReader,
      this, touchReaderDrawerState, std::move(buttonPreviewModel));
  if (!menuActivity) {
    LOG_ERR("ERS", "Could not allocate reader drawer");
    resumeReadingPaceTimer("reader_menu_oom");
    requestUpdate();
    return;
  }
  menuActivity->setChapterTitle(std::move(chapterTitle));
#if CROSSDINK_SCALABLE_FONTS
  menuActivity->setPublisherBodyFontProbe(
      [](void* context) -> uint32_t {
        auto* reader = static_cast<EpubReaderActivity*>(context);
        return reader->section && !reader->activeFootnotePreview ? reader->section->publisherBodyFontFamily() : 0;
      },
      this);
#endif
  startActivityForResult(std::move(menuActivity), [this](const ActivityResult& result) {
#if !CROSSDINK_APP_CAP_TOUCH
    const auto heapAfterMenu = MemoryBudget::snapshot();
    LOG_DBG("ERDM", "Button drawer returned: free=%lu maxAlloc=%lu", heapAfterMenu.freeHeap,
            heapAfterMenu.maxAllocHeap);
#endif
    if (const auto* chapter = std::get_if<ChapterResult>(&result.data)) {
      touchReaderDrawerState = chapter->drawerState;
      applyOrientation(chapter->orientation);
      if (chapter->settingsChanged) {
        // Locked first: a render between the join and the reload would start new
        // workers on the fonts about to be unloaded.
        RenderLock lock(*this);
        waitDrawAhead(/*publish=*/false);
        ensureReaderSdFontLoaded(renderer, epub.get());
        workerLaneMissFontId = 0;
        prepareCurrentSectionForRelayout();
        section.reset();
      }
      {
        RenderLock lock(*this);
        clearFootnotePreviewState();
        currentSpineIndex = chapter->spineIndex;
        pendingAnchor = chapter->anchor;
        nextPageNumber = 0;
        section.reset();
      }
      armReadingPaceWarmup("chapter_jump");
      pauseReadingPaceTimer("chapter_jump");
      requestUpdate();
      return;
    }
    if (const auto* clipping = std::get_if<ClippingJumpResult>(&result.data)) {
      applyOrientation(clipping->orientation);
      if (clipping->settingsChanged) {
        // Locked first: a render between the join and the reload would start new
        // workers on the fonts about to be unloaded.
        RenderLock lock(*this);
        waitDrawAhead(/*publish=*/false);
        ensureReaderSdFontLoaded(renderer, epub.get());
        workerLaneMissFontId = 0;
        prepareCurrentSectionForRelayout();
        section.reset();  // Force re-layout with changed reader settings
      }
      handleClippingJump(*clipping);
      requestUpdate();
      return;
    }

    // Always apply orientation change even if the menu was cancelled
    const auto* menu = std::get_if<MenuResult>(&result.data);
    if (menu == nullptr) {
      resumeReadingPaceTimer("reader_menu_return");
      requestUpdate();
      return;
    }
    touchReaderDrawerState =
        menu->reopenDrawer ? menu->drawerState : initialReaderDrawerState(mappedInput.hasTouchHardware());
    applyOrientation(menu->orientation);
    if (menu->settingsChanged && hasReaderSettingsChange(menu->changeMask, ReaderSettingsChangeMask::Relayout)) {
      // Locked first: a render between the join and the reload would start new
      // workers on the fonts about to be unloaded.
      RenderLock lock(*this);
      waitDrawAhead(/*publish=*/false);
      ensureReaderSdFontLoaded(renderer, epub.get());
      workerLaneMissFontId = 0;
      prepareCurrentSectionForRelayout();
      section.reset();  // Force re-layout with changed reader settings
    }
    resumeReadingPaceTimer("reader_menu_return");
    if (!result.isCancelled) {
      if (menu->action == static_cast<int>(EpubReaderMenuAction::GO_TO_PERCENT) && menu->drawerValue >= 0) {
        // The touch drawer's Percent pane reports centipercent (see EpubReaderDrawerActivity::percent).
        jumpToPercent(static_cast<float>(menu->drawerValue) / 100.0f);
        return;
      }
      if (menu->action == static_cast<int>(EpubReaderMenuAction::GO_TO_STABLE_PAGE) && menu->drawerPage > 0) {
        jumpToStablePage(menu->drawerPage);
        return;
      }
      if (menu->action == static_cast<int>(EpubReaderMenuAction::AUTO_PAGE_TURN) && menu->drawerValue >= 0) {
        setAutoPageTurnIntervalSeconds(static_cast<uint16_t>(menu->drawerValue));
        return;
      }
      const auto action = static_cast<EpubReaderMenuAction>(menu->action);
      const bool returnToReaderMenu = menu->reopenDrawer;
      if (action == EpubReaderMenuAction::SYNC || action == EpubReaderMenuAction::NEARBY_POSITION_SYNC ||
          action == EpubReaderMenuAction::SEND_NEARBY_BOOK) {
        PendingOverlayResume resume;
        resume.origin = PendingOverlayOrigin::Reader;
        resume.overlay = PendingOverlayType::ReaderDrawer;
        resume.tab = static_cast<uint8_t>(menu->drawerState.tab);
        resume.pane = static_cast<uint8_t>(menu->drawerState.pane);
        resume.selectedIndex = menu->drawerState.selectedIndex;
        resume.scrollPosition = menu->drawerState.pane == ReaderDrawerPane::Root
                                    ? menu->drawerState.rootTopIndex[static_cast<size_t>(menu->drawerState.tab)]
                                    : menu->drawerState.paneTopIndex;
        resume.bookPath = epub->getPath();
        onReaderMenuConfirm(action, returnToReaderMenu, &resume);
      } else {
        onReaderMenuConfirm(action, returnToReaderMenu);
      }
      if (menu->reopenDrawer &&
          (action == EpubReaderMenuAction::BOOKMARK_TOGGLE || action == EpubReaderMenuAction::TOGGLE_COMPLETED ||
           action == EpubReaderMenuAction::RESET_READING_PACE ||
           action == EpubReaderMenuAction::TOGGLE_BOOK_STATS_TRACKING)) {
        openReaderMenu();
      }
    }
  });
}

void EpubReaderActivity::showBuildPopup() {
  if (!buildPopupPending || !renderer.hasFrameBuffer()) return;
  openingFeedback.showIndexing(renderer);                      // drawPopup() already refreshes with a FAST waveform
  if (!renderer.fastTracksPanel()) pagesUntilFullRefresh = 1;  // see showIndexingPopup
  buildPopupPending = false;
}

void EpubReaderActivity::buildWorkerMain(void* param) {
  auto* self = static_cast<EpubReaderActivity*>(param);
  auto& job = self->buildWorker;
  // A loan here would leave the page to recompose on this PSRAM-stack task.
  GfxRenderer::FrameBufferLoanBlock noLoans;
  RenderLock::backgroundHolder.store(xTaskGetCurrentTaskHandle(), std::memory_order_relaxed);
  int pages = 0;
  const unsigned long start = millis();
  while (!job.stop.load() && !self->backgroundBuildYieldForInput.load(std::memory_order_relaxed)) {
    // Bounded, so stop is seen while onExit's caller holds the lock.
    RenderLock lock(RenderLock::WAIT_TICK_MS);
    if (!lock.ownsLock()) continue;
    if (job.stop.load() || self->backgroundBuildYieldForInput.load(std::memory_order_relaxed) ||
        !self->sectionBuildWantsTick()) {
      break;
    }
    const bool more = self->backgroundBuildTick();
    ++pages;
    if (!more) break;
    lock.unlock();
    // The render task and loop() get the lock between pages.
    vTaskDelay(1);
  }
  RenderLock::backgroundHolder.store(nullptr, std::memory_order_relaxed);
  LOG_DBG("ERS", "Section build worker: %d page tick(s) in %lums, stack left %u", pages, millis() - start,
          static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
  powerManager.endBackgroundWork();
  InputTask::wakeLoop();  // loop() joins and, if the build still wants ticks, restarts it
  // The activity may be destroyed as soon as this is given.
  xSemaphoreGive(job.done);
  parkPsramWorker();
}

void EpubReaderActivity::joinBuildWorker(const bool stop) {
  if (!buildWorker.task) return;
  if (stop) buildWorker.stop.store(true);
  if (xSemaphoreTake(buildWorker.done, stop ? portMAX_DELAY : 0) != pdTRUE) return;
  deletePsramWorker(buildWorker.task);
  buildWorker.task = nullptr;
}

bool EpubReaderActivity::backgroundBuildTick() {
  releaseGrayscaleStripScratch();
  if (!backgroundSectionBuildHasHeap()) return false;
  if (!section || !section->isBuilding()) return nextSectionBuildTick();
  // Finish the font prewarm skipped for a faster first page, once the next pages are
  // ready so a quick page turn never waits on it.
  if (static_cast<int>(section->pageCount) > section->currentPage + BACKGROUND_PREWARM_PAGES_AHEAD &&
      section->prewarmSomeMore()) {
    return true;
  }
  if (!section->buildSomeMore(BACKGROUND_BUILD_PAGES_PER_TICK)) {
    LOG_ERR("ERS", "Background section build failed");
    if (section->lastBuildLayoutAbortedForLowMemory() && section->pageCount > 0) {
      partialRebuildAbortedForLowMemory = true;
      LOG_ERR("ERS", "Background section build suspended for low heap; not retrying for this section");
      return false;
    }
    sectionCacheRepair.markFailed(currentSpineIndex);
    section.reset();
    requestUpdate();
    return false;
  }
  if (section->isBuildComplete()) {
    sectionCacheRepair.markCommitted(currentSpineIndex);
    const bool repositioned = applyDeferredReposition();
    (void)repositioned;
    requestUpdate();
    return false;
  }
  return true;
}

void EpubReaderActivity::queueNextSectionBuild() {
  const int next = currentSpineIndex + 1;
  if (nextSection || nextSectionSpine == next || !section || section->isBuilding() || section->isPartial() ||
      activeFootnotePreview || buildViewportWidth == 0 || next >= epub->getSpineItemsCount() ||
      section->currentPage + NEXT_SECTION_BUILD_PAGES_LEFT < static_cast<int>(section->pageCount) ||
      millis() - lastRenderCompleteMs < NEXT_SECTION_BUILD_IDLE_MS) {
    return;
  }
  nextSectionSpine = next;
  // A big chapter's inflate would hold RenderLock long enough to delay a tap; it keeps its Indexing popup.
  if (epub->getCumulativeSpineItemSize(next) - epub->getCumulativeSpineItemSize(currentSpineIndex) >
      BUILD_POPUP_BYTE_THRESHOLD) {
    LOG_DBG("ERS", "Next chapter too big to prebuild: spine=%d", next);
    return;
  }
  // Same font, mode and viewport the chapter open uses, so it finds this cache.
  const SectionBuildProfile profile = buildProfileForRenderMode(normalizeRenderMode(SETTINGS.epubRenderMode));
  nextSectionSpec =
      readerRenderSpecForProfile(SETTINGS.getReaderFontId(), buildViewportWidth, buildViewportHeight, profile);
  nextSectionSuffix = sectionCacheSuffixForRenderMode(profile.renderMode);
  nextSection = makeUniqueNoThrow<Section>(epub, next, renderer, nextSectionSuffix);
  if (!nextSection) LOG_ERR("ERS", "Failed to allocate next-chapter section for spine %d", next);
}

bool EpubReaderActivity::nextSectionBuildTick() {
  if (!nextSection) return false;
  const int spine = nextSectionSpine;
  if (!nextSection->isBuilding()) {
    if (nextSection->loadSectionFile(nextSectionSpec) && !nextSection->isPartial()) {
      LOG_DBG("ERS", "Next chapter already cached: spine=%d pages=%u", spine, nextSection->pageCount);
      nextSection.reset();
      return false;
    }
    if (!nextSection->isPartial()) {
      nextSection = makeUniqueNoThrow<Section>(epub, spine, renderer, nextSectionSuffix);
      if (!nextSection) {
        LOG_ERR("ERS", "Failed to allocate next-chapter section builder for spine %d", spine);
        return false;
      }
    }
    if (!nextSection->startBuild(nextSectionSpec)) {
      LOG_ERR("ERS", "Failed to start next-chapter build: spine=%d", spine);
      nextSection.reset();
      return false;
    }
    LOG_DBG("ERS", "Next chapter build started: spine=%d pages=%u", spine, nextSection->pageCount);
    return true;
  }
  if (!nextSection->buildSomeMore(BACKGROUND_BUILD_PAGES_PER_TICK)) {
    LOG_ERR("ERS", "Next-chapter build failed: spine=%d", spine);
    nextSection.reset();
    return false;
  }
  if (nextSection->isBuildComplete()) {
    LOG_DBG("ERS", "Next chapter built: spine=%d pages=%u", spine, nextSection->pageCount);
    nextSection.reset();
    return false;
  }
  return true;
}

void EpubReaderActivity::invalidatePageBufferAfterBuild(const uint32_t loansBefore) {
  if (renderer.frameBufferLoanCount() == loansBefore) return;
  pageBufferStale.store(true, std::memory_order_relaxed);
  if (!section) {
    // A failed build dropped the section and already asked render() for a new base.
    requestUpdate();
    return;
  }
  // This runs under RenderLock. Recompose in RAM before releasing it: global
  // badges, sleep overlays and dictionary selection can reuse the frame before
  // a deferred render is dispatched. The panel already holds this same page.
  if (restoreCurrentPageBufferAfterSilentIndex()) {
    pageBufferStale.store(false, std::memory_order_relaxed);
  } else {
    // A storage failure must not expose the returned white frame to overlays.
    renderer.clearScreen(ReaderUtils::readerBackgroundColor());
    GUI.drawPopup(renderer, tr(STR_PAGE_LOAD_ERROR));
    renderer.displayBuffer();
    requestUpdate();
  }
}

void EpubReaderActivity::restoreStalePageBufferForInputLock() {
  if (!pageBufferStale.load(std::memory_order_relaxed)) return;
  // Outside RenderLock: consume the pending recovery render before main.cpp
  // snapshots and refreshes the badge. A failed recovery already has an error
  // frame from invalidatePageBufferAfterBuild(), rather than blank storage.
  (void)requestUpdateAndWait();
  {
    RenderLock lock(*this);
    // A render can return after scheduling another SD/page-load retry. It may
    // have cleared the buffer without composing anything the badge can reuse.
    if (pageBufferStale.load(std::memory_order_relaxed)) {
      renderer.clearScreen(ReaderUtils::readerBackgroundColor());
      GUI.drawPopup(renderer, tr(STR_PAGE_LOAD_ERROR));
      renderer.displayBuffer();
    }
  }
  pauseReadingPaceTimer("quick_lock");
}

bool EpubReaderActivity::renderQuickActionsPopup() {
  return !pageBufferStale.load(std::memory_order_relaxed) && quickActionsPopup.processRender(renderer, mappedInput);
}

bool EpubReaderActivity::backgroundBuildCanUsePageBuffer() const {
  // Drawers are child activities and suspend this loop. In-reader popups and
  // toast region restores paint in place and must retain their composed base.
  return !pageBufferStale.load(std::memory_order_relaxed) && !quickActionsPopup.isActive() && !pendingRenderModeToast &&
         !pendingSafeModeToast;
}

bool EpubReaderActivity::backgroundSectionBuildHasHeap() {
  const auto heap = MemoryBudget::snapshot();
  // Allocations over 512 B go to PSRAM where it exists (CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL), so a
  // fragmented internal heap must not stall the build there; it still needs the internal total.
  const uint32_t minMaxAlloc =
      MemoryBudget::psramSnapshot().maxAllocHeap >= MemoryBudget::EPUB_TEXT_LAYOUT_MIN_MAX_ALLOC
          ? 0
          : MemoryBudget::EPUB_TEXT_LAYOUT_MIN_MAX_ALLOC;
  if (MemoryBudget::hasHeap(heap, MemoryBudget::EPUB_TEXT_LAYOUT_MIN_FREE, minMaxAlloc)) {
    backgroundBuildPausedForLowMemory = false;
    return true;
  }

  if (!backgroundBuildPausedForLowMemory) {
    LOG_DBG("ERS", "Pausing background section build: low heap (free=%lu, maxAlloc=%lu, need %lu/%lu)", heap.freeHeap,
            heap.maxAllocHeap, MemoryBudget::EPUB_TEXT_LAYOUT_MIN_FREE, minMaxAlloc);
  }
  backgroundBuildPausedForLowMemory = true;
  return false;
}

void EpubReaderActivity::idlePrewarmNextPage() {
  RenderLock lock(*this, RenderLock::Mode::Try);
  if (!lock.ownsLock()) return;

  if (!section || section->isBuilding() || activeFootnotePreview || automaticPageTurnActive ||
      !renderer.hasFrameBuffer() || lastRenderCompleteMs == 0 ||
      (millis() - lastRenderCompleteMs) < IDLE_SD_FONT_PREWARM_DELAY_MS) {
    return;
  }
  prewarmNextPageFonts("Idle");
  prerenderNextPage();
  prefetchImageCaches();
}

void EpubReaderActivity::prefetchImageCaches() {
  auto& job = imageCacheWorker;
  // The shown page's own job is left for its redraw; a finished prefetch is
  // joined so the other side can start.
  if (job.task && ((job.spine == currentSpineIndex && job.pageIndex == section->currentPage) ||
                   !joinImageCacheWorker(/*cancel=*/false))) {
    return;
  }
  if (imagePrefetchAnchorSection != section.get() || imagePrefetchAnchorSpine != currentSpineIndex ||
      imagePrefetchAnchorPage != section->currentPage) {
    imagePrefetchAnchorSection = section.get();
    imagePrefetchAnchorSpine = currentSpineIndex;
    imagePrefetchAnchorPage = section->currentPage;
    imagePrefetchTried = 0;
  }
  // A one-page turn gives the direction. After an open, a jump or a relayout
  // there is none: the next page, then the previous one.
  const bool turned =
      turnFromSpine == currentSpineIndex && turnFromPage == section->currentPage + (lastTurnBackward ? 1 : -1);
  int steps[2] = {lastTurnBackward ? -1 : 1, 0};
  if (!turned) {
    steps[0] = 1;
    steps[1] = -1;
  }
  for (const int step : steps) {
    const uint8_t bit = step > 0 ? 1 : 2;
    const int target = section->currentPage + step;
    if (step == 0 || (imagePrefetchTried & bit)) continue;
    // Past either end: the neighbouring chapter's first (forward) or last (back) page.
    const bool otherChapter = target < 0 || target >= static_cast<int>(section->pageCount);
    const int spine = otherChapter ? currentSpineIndex + step : currentSpineIndex;
    // A next chapter still being built holds its file open; the turn draws it as before.
    if (otherChapter && (section->isPartial() || buildViewportWidth == 0 || spine < 0 ||
                         spine >= epub->getSpineItemsCount() || (step > 0 && nextSection))) {
      continue;
    }
    imagePrefetchTried |= bit;
    // One page read per idle pass; the other side waits for the next one.
    std::unique_ptr<Page> page;
    int pageIndex = target;
    if (otherChapter) {
      // That chapter's cached section file, same spec the chapter open uses.
      const SectionBuildProfile profile = buildProfileForRenderMode(normalizeRenderMode(SETTINGS.epubRenderMode));
      const ReaderRenderSpec spec =
          readerRenderSpecForProfile(SETTINGS.getReaderFontId(), buildViewportWidth, buildViewportHeight, profile);
      auto other =
          makeUniqueNoThrow<Section>(epub, spine, renderer, sectionCacheSuffixForRenderMode(profile.renderMode));
      if (other && other->loadSectionFile(spec) && !other->isPartial() && other->pageCount > 0) {
        pageIndex = step > 0 ? 0 : static_cast<int>(other->pageCount) - 1;
        page = other->loadPage(pageIndex);
      }
    } else {
      page = section->loadPage(target);
    }
    if (!page || !page->hasImagesNeedingDecode()) return;
    const ReaderViewportLayout layout = computeReaderViewportLayout(renderer, automaticPageTurnActive);
    if (startImageCacheWorker(*page, layout.marginLeft, layout.marginTop, spine, pageIndex)) {
      LOG_DBG("ERS", "Prefetching image caches for spine %d page %d", spine, pageIndex);
    }
    return;
  }
}

void EpubReaderActivity::clearPrerenderedPage() {
  waitDrawAhead(/*publish=*/false);
  prerenderedReady = false;
  prerenderedPage.reset();
  prerenderAttemptSection = nullptr;
}

std::unique_ptr<Page> EpubReaderActivity::takePrerenderedPage(const uint32_t layoutKey) {
  waitDrawAhead(/*publish=*/true);
  if (!prerenderedReady) return nullptr;
  prerenderedReady = false;
  auto page = std::move(prerenderedPage);
  const bool matches = section && !activeFootnotePreview && prerenderedSection == section.get() &&
                       prerenderedSpine == currentSpineIndex && prerenderedPageIndex == section->currentPage &&
                       prerenderedKey == layoutKey;
  return matches ? std::move(page) : nullptr;
}

// Draws the next page into a PSRAM frame while the reader is idle, so the turn
// only copies it in and adds the status bar. The live framebuffer is saved and
// restored around the draw, and nothing is sent to the panel.
void EpubReaderActivity::prerenderNextPage() {
  if (!section || section->isBuilding() || prerenderedReady || !psramHeapAvailable() || !renderer.hasFrameBuffer()) {
    return;
  }
  const int nextPage = section->currentPage + 1;
  if (nextPage >= static_cast<int>(section->pageCount)) return;
  if (prerenderAttemptSection == section.get() && prerenderAttemptSpine == currentSpineIndex &&
      prerenderAttemptPage == nextPage) {
    return;
  }
  prerenderAttemptSection = section.get();
  prerenderAttemptSpine = currentSpineIndex;
  prerenderAttemptPage = nextPage;
  // Runs after the main loop has dropped to the lowest CPU clock.
  HalPowerManager::Lock powerLock;

  auto page = section->loadPage(nextPage);
  if (!page || page->hasImages()) return;

  const size_t frameBytes = renderer.getBufferSize();
  if (!prerenderFrameBuffer) prerenderFrameBuffer = makePsramByteBufferNoThrow(frameBytes);
  if (!prerenderSavedFrame) prerenderSavedFrame = makePsramByteBufferNoThrow(frameBytes);
  if (!prerenderFrameBuffer || !prerenderSavedFrame) return;

  const unsigned long startedAt = millis();
  const int fontId = activeSectionFontId != 0 ? activeSectionFontId : SETTINGS.getReaderFontId();
  const ReaderViewportLayout layout = computeReaderViewportLayout(renderer, automaticPageTurnActive);
  const bool foregroundBlack = ReaderUtils::readerForegroundBlack();

  // Same glyph preparation as renderContents(): scan, prewarm, then draw.
  std::optional<FontCacheManager::PrewarmScope> scope;
  if (auto* fcm = renderer.getFontCacheManager()) {
    scope.emplace(*fcm, FontCacheManager::PreparationPolicy::Normal);
    page->renderText(renderer, fontId, layout.marginLeft, layout.marginTop);
    if (!scope->endScanAndPrewarm()) return;
  }

  uint8_t* frame = renderer.getFrameBuffer();
  memcpy(prerenderSavedFrame.get(), frame, frameBytes);
  renderer.clearScreen(ReaderUtils::readerBackgroundColor());
  page->render(renderer, fontId, layout.marginLeft, layout.marginTop, foregroundBlack);
  // Clipping ranges are resolved against section->currentPage.
  const int visiblePage = section->currentPage;
  section->currentPage = nextPage;
  drawClippingHighlights(*page, fontId, layout.marginTop, layout.marginLeft);
  section->currentPage = visiblePage;
  drawPublisherPageMarkers(renderer, *page, layout.marginTop, renderer.getScreenHeight() - layout.marginBottom,
                           foregroundBlack);
  memcpy(prerenderFrameBuffer.get(), frame, frameBytes);
  memcpy(frame, prerenderSavedFrame.get(), frameBytes);

  prerenderedPage = std::move(page);
  prerenderedSection = section.get();
  prerenderedSpine = currentSpineIndex;
  prerenderedPageIndex = nextPage;
  prerenderedKey = prerenderLayoutKey(renderer, layout, fontId);
  prerenderedReady = true;
  LOG_DBG("ERS", "Prerendered spine=%d page=%d in %lums", currentSpineIndex, nextPage, millis() - startedAt);
}

void EpubReaderActivity::startDrawAhead(const int fontId, const int marginTop, const int marginLeft,
                                        const int contentBottom, const uint32_t layoutKey) {
#if defined(portNUM_PROCESSORS) && portNUM_PROCESSORS > 1
  if (!drawAheadMutex || !drawAhead.done || !section || section->isBuilding() || prerenderedReady ||
      automaticPageTurnActive || !psramHeapAvailable() || !renderer.hasFrameBuffer() ||
      renderer.getRenderMode() != GfxRenderer::BW) {
    return;
  }
  const int nextPage = section->currentPage + 1;
  if (nextPage >= static_cast<int>(section->pageCount)) return;
  if (prerenderAttemptSection == section.get() && prerenderAttemptSpine == currentSpineIndex &&
      prerenderAttemptPage == nextPage) {
    return;
  }
  // SD fonts and clipping highlights read the SD card through state the
  // render task owns; the idle path draws those pages instead.
  if (fontId == workerLaneMissFontId || !renderer.fontMeasuresWithoutSd(fontId) ||
      !renderer.fontMeasuresWithoutSd(SMALL_FONT_ID) || CLIPPINGS.hasClippings()) {
    return;
  }
#if CROSSDINK_SCALABLE_FONTS
  // Publisher faces register in the render task's font map only; the idle path draws those chapters.
  if (section->usesPublisherFonts()) return;
#endif
  // Sized like the S3 reader render task, which draws the same pages.
  constexpr uint32_t STACK_BYTES = 24576;
  xSemaphoreTake(drawAheadMutex, portMAX_DELAY);
  if (drawAhead.task || drawAhead.pending) {
    xSemaphoreGive(drawAheadMutex);
    return;
  }
  prerenderAttemptSection = section.get();
  prerenderAttemptSpine = currentSpineIndex;
  prerenderAttemptPage = nextPage;
  const unsigned long kickStartedAt = millis();
  // The page is read here: the section file belongs to the render task.
  auto page = section->loadPage(nextPage);
  if (!prerenderFrameBuffer) prerenderFrameBuffer = makePsramByteBufferNoThrow(renderer.getBufferSize());
  bool ready = page && !page->hasImages() && prerenderFrameBuffer;
  if (ready && !drawAhead.renderer) {
    // Kept for the reader session: a few hundred bytes plus the decompressor's
    // glyph caches, which fill only while a page is drawn ahead.
    drawAhead.renderer = renderer.makeOffscreen(prerenderFrameBuffer.get());
    drawAhead.decompressor = makeUniqueNoThrow<FontDecompressor>();
    if (drawAhead.renderer && drawAhead.decompressor && drawAhead.decompressor->init()) {
      drawAhead.fontCache =
          makeUniqueNoThrow<FontCacheManager>(drawAhead.renderer->getFontMap(), drawAhead.renderer->getSdCardFonts());
    }
    if (drawAhead.fontCache) {
      drawAhead.fontCache->setFontDecompressor(drawAhead.decompressor.get());
      drawAhead.renderer->setFontCacheManager(drawAhead.fontCache.get());
    } else {
      LOG_ERR("ERS", "Cannot allocate draw-ahead renderer");
      drawAhead.renderer.reset();
      drawAhead.decompressor.reset();
    }
  }
  ready = ready && drawAhead.fontCache;
  if (ready) {
    drawAhead.renderer->syncOffscreenFrom(renderer, prerenderFrameBuffer.get());
    ready =
        drawAhead.renderer->copyFontFrom(renderer, fontId) && drawAhead.renderer->copyFontFrom(renderer, SMALL_FONT_ID);
  }
  if (ready) {
    drawAhead.page = std::move(page);
    drawAhead.section = section.get();
    drawAhead.spine = currentSpineIndex;
    drawAhead.pageIndex = nextPage;
    drawAhead.fontId = fontId;
    drawAhead.marginTop = marginTop;
    drawAhead.marginLeft = marginLeft;
    drawAhead.contentBottom = contentBottom;
    drawAhead.key = layoutKey;
    drawAhead.foregroundBlack = ReaderUtils::readerForegroundBlack();
    drawAhead.background = ReaderUtils::readerBackgroundColor();
    drawAhead.drawn = false;
    drawAhead.laneMissed = false;
    powerManager.beginBackgroundWork();
    if (!startPsramWorker(drawAheadWorkerMain, "DrawAhead", STACK_BYTES, this, &drawAhead.task)) {
      drawAhead.task = nullptr;
      drawAhead.page.reset();
      powerManager.endBackgroundWork();
      LOG_ERR("ERS", "Cannot start draw-ahead worker");
    } else {
      LOG_DBG("ERS", "Draw-ahead kicked page=%d in %lums", nextPage, millis() - kickStartedAt);
    }
  }
  xSemaphoreGive(drawAheadMutex);
#else
  (void)fontId;
  (void)marginTop;
  (void)marginLeft;
  (void)contentBottom;
  (void)layoutKey;
#endif
}

void EpubReaderActivity::kickDrawAhead() {
  const int drawFontId = activeSectionFontId != 0 ? activeSectionFontId : SETTINGS.getReaderFontId();
  const ReaderViewportLayout drawLayout = computeReaderViewportLayout(renderer, automaticPageTurnActive);
  startDrawAhead(drawFontId, drawLayout.marginTop, drawLayout.marginLeft,
                 renderer.getScreenHeight() - drawLayout.marginBottom,
                 prerenderLayoutKey(renderer, drawLayout, drawFontId));
}

void EpubReaderActivity::drawAheadWorkerMain(void* param) {
  auto* self = static_cast<EpubReaderActivity*>(param);
  self->runDrawAhead();
  // Released here, not at the join: the join waits for the next page turn.
  powerManager.endBackgroundWork();
  PerfLog::noteTaskExit("DrawAhead");
  // The activity may be destroyed as soon as this is given.
  xSemaphoreGive(self->drawAhead.done);
  parkPsramWorker();
}

// Worker task: touches only the offscreen renderer, its font cache and the job.
void EpubReaderActivity::runDrawAhead() {
  auto& job = drawAhead;
  auto& target = *job.renderer;
  const unsigned long startedAt = millis();
  bool drawn = false;
  {
#if CROSSDINK_SCALABLE_FONTS
    ScalableFontWorkerLane fontLane;
#endif
    // Same glyph preparation as renderContents(): scan, prewarm, then draw.
    FontCacheManager::PrewarmScope scope(*job.fontCache, FontCacheManager::PreparationPolicy::Normal);
    job.page->renderText(target, job.fontId, job.marginLeft, job.marginTop);
    if (scope.endScanAndPrewarm()) {
      target.clearScreen(job.background);
      job.page->render(target, job.fontId, job.marginLeft, job.marginTop, job.foregroundBlack);
      drawPublisherPageMarkers(target, *job.page, job.marginTop, job.contentBottom, job.foregroundBlack);
      drawn = true;
    }
#if CROSSDINK_SCALABLE_FONTS
    if (fontLane.missed()) {
      drawn = false;
      job.laneMissed = true;
    }
#endif
  }
  job.drawn = drawn;
  LOG_DBG("ERS", "Drew ahead spine=%d page=%d on core %d in %lums (ok=%u)", job.spine, job.pageIndex, xPortGetCoreID(),
          millis() - startedAt, drawn ? 1U : 0U);
}

void EpubReaderActivity::waitDrawAhead(const bool publish) {
  if (!drawAheadMutex) return;
  xSemaphoreTake(drawAheadMutex, portMAX_DELAY);
  if (drawAhead.task) {
    // One page draw; the worker takes no lock this task may hold.
    xSemaphoreTake(drawAhead.done, portMAX_DELAY);
    deletePsramWorker(drawAhead.task);
    drawAhead.task = nullptr;
    drawAhead.pending = true;
  }
  if (drawAhead.pending) {
    drawAhead.pending = false;
    if (drawAhead.laneMissed) {
      // Let the idle path draw this page on the render lane instead.
      workerLaneMissFontId = drawAhead.fontId;
      prerenderAttemptPage = -1;
    }
    if (publish && drawAhead.drawn) {
      prerenderedPage = std::move(drawAhead.page);
      prerenderedSection = drawAhead.section;
      prerenderedSpine = drawAhead.spine;
      prerenderedPageIndex = drawAhead.pageIndex;
      prerenderedKey = drawAhead.key;
      prerenderedReady = true;
    }
    drawAhead.page.reset();
  }
  xSemaphoreGive(drawAheadMutex);
}

// Scans the next page's text so its SD-font glyphs are resident before the turn.
// Callers hold the render lock (idle path) or run inside a render.
void EpubReaderActivity::prewarmNextPageFonts(const char* when) {
  if (!section || section->isBuilding()) return;

  const int renderFontId = activeSectionFontId != 0 ? activeSectionFontId : SETTINGS.getReaderFontId();
  if (!renderer.isSdCardFont(renderFontId) ||
      (idlePrewarmSpine == currentSpineIndex && idlePrewarmPage == section->currentPage &&
       idlePrewarmFontId == renderFontId)) {
    return;
  }

  const int nextPage = section->currentPage + 1;
  if (nextPage >= section->pageCount) {
    return;
  }

  const auto heap = MemoryBudget::snapshot();
  if (!MemoryBudget::hasHeap(heap, IDLE_SD_FONT_PREWARM_MIN_FREE, IDLE_SD_FONT_PREWARM_MIN_MAX_ALLOC)) {
    return;
  }

  // The scan loads one serialized page and may grow persistent SD-font mini buffers. Keep it
  // behind both free-heap and contiguous-block gates, and run it once per visible page/font.
  idlePrewarmSpine = currentSpineIndex;
  idlePrewarmPage = section->currentPage;
  idlePrewarmFontId = renderFontId;
  // The idle path runs after the main loop has dropped to the lowest CPU clock.
  HalPowerManager::Lock powerLock;

  auto page = section->loadPage(nextPage);
  if (!page) {
    LOG_DBG("ERS", "%s SD font prewarm skipped: failed to load spine=%d page=%d", when, currentSpineIndex, nextPage);
    return;
  }

  auto* fcm = renderer.getFontCacheManager();
  if (!fcm) {
    LOG_DBG("ERS", "%s SD font prewarm skipped: no font cache manager", when);
    return;
  }

  const unsigned long startedAt = millis();
  auto scope = fcm->createPrewarmScope();
  page->renderText(renderer, renderFontId, 0, 0);
  scope.endScanAndPrewarm();
  LOG_DBG("ERS", "%s SD font prewarm: spine=%d page=%d in %lums", when, currentSpineIndex, nextPage,
          millis() - startedAt);
}

// One dismissal rule for every transient reader confirmation: it clears when its
// dwell time elapses or the reader presses a navigation button.
bool EpubReaderActivity::transientFeedbackDismissed(const unsigned long showTimeMs) const {
  if ((millis() - showTimeMs) >= Toast::DURATION_MS) {
    return true;
  }
  return mappedInput.wasReleased(MappedInputManager::Button::Left) ||
         mappedInput.wasReleased(MappedInputManager::Button::Right) ||
         mappedInput.wasReleased(MappedInputManager::Button::Up) ||
         mappedInput.wasReleased(MappedInputManager::Button::Down);
}

uint32_t EpubReaderActivity::msUntilTimedWork() const {
  if (!automaticPageTurnActive) return UINT32_MAX;
  const unsigned long elapsed = millis() - lastPageTurnTime;
  return elapsed >= pageTurnDuration ? 0 : pageTurnDuration - elapsed;
}

bool EpubReaderActivity::offerKeptPosition() {
  static constexpr float SAME_PROGRESS_EPSILON = 0.001f;  // as Smart Sync: 0.1 percentage points
  const auto offer = std::move(keptOffer);                // offered once per open
  float local = 0.0f;
  {
    RenderLock lock(*this);
    local = getCurrentBookProgressPercent() / 100.0f;
  }
  const float remote = offer->entry.percentage;
  if (remote - local <= SAME_PROGRESS_EPSILON) {
    // This reader is already there or further along: nothing to offer. When
    // ahead, queue its position so the next sync sends it.
    KeptPosition::resolve(epub->getPath(), *offer, local - remote > SAME_PROGRESS_EPSILON);
    return false;
  }

  char body[128];
  const char* device = offer->entry.device[0] ? offer->entry.device : tr(STR_SYNC_REMOTE_TITLE);
  snprintf(body, sizeof(body), tr(STR_KEPT_POSITION_FORMAT), static_cast<int>(remote * 100.0f + 0.5f), device);
  auto prompt = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_PROGRESS_FOUND), body, true);
  if (!prompt) {
    LOG_ERR("ERS", "OOM: kept position prompt; kept for the next open or sync");
    return false;
  }
  prompt->setConfirmOption(tr(STR_CONTINUE), true);
  prompt->setCancelOption(tr(STR_STAY_HERE));
  pauseReadingPaceTimer("kept_position_prompt");
  startActivityForResult(std::move(prompt), [this, kept = *offer](const ActivityResult& result) {
    resumeReadingPaceTimer("kept_position_return");
    if (result.isCancelled) {
      // Stay here (or Back): this reader's position wins at the next sync.
      KeptPosition::resolve(epub->getPath(), kept, true);
      requestUpdate();
      return;
    }
    clearPendingManualPageTurns(true, "kept_position");
    RenderLock lock(*this);
    int totalPages = std::max(1, cachedChapterTotalPageCount);
    if (section) {
      totalPages = section->estimatedTotalPages();
      cacheCurrentSectionPosition();  // the fallback if the kept position does not map
    }
    section.reset();  // mapping reads this chapter's section cache
    CrossPointPosition pos;
    if (KOReaderSyncActivity::mapRemoteProgress(epub, renderer, kept.entry.toProgress(kept.document),
                                                KOREADER_STORE.getMatchMethod(), currentSpineIndex, totalPages, pos)) {
      // As onEnter() restores saved progress; the next page save stores it.
      clearFootnotePreviewState();
      footnoteDepth = 0;
      pendingAnchor.clear();
      currentSpineIndex = pos.spineIndex;
      nextPageNumber = pos.pageNumber;
      cachedSpineIndex = currentSpineIndex;
      cachedChapterPageNumber = pos.pageNumber;
      cachedChapterTotalPageCount = std::max(pos.totalPages, pos.pageNumber + 1);
      cachedPageParagraphIndex = UINT16_MAX;
      cachedVisibleTextOffset.reset();
      pendingRelayoutReposition = pos.hasVisibleTextOffset;
      if (pos.hasVisibleTextOffset) cachedVisibleTextOffset = pos.visibleTextOffset;
      armReadingPaceWarmup("kept_position");
      KeptPosition::resolve(epub->getPath(), kept, false);
    } else {
      // Left kept: Sync Book reports why it can't be applied (re-optimize the EPUB).
      LOG_ERR("ERS", "Cannot map kept position for %s", epub->getPath().c_str());
    }
    requestUpdate();
  });
  return true;
}

void EpubReaderActivity::loop() {
  // Never wait for a page render here: input queued during one must still reach the turn queue.
  pluginEvents.pollWhenIdle(getCurrentBookPath());
  // Off the open path: the write overlaps the first page's ink, and it lands
  // before anything below can save this session's stats.
  if (firstPageShown) {
    ReaderExitSave::flushStats();
    // Recents and the sync pull touch the SD, which the first page's render waits on.
    finishOpenTail();
  }
  syncStatsTrackingState();
  if (pendingTtfRenderRelayout && epub) {
    relayoutAfterTtfRenderChange();
    requestUpdate();
  }
  if (aaRedrawPending.load(std::memory_order_acquire) && !RenderLock::peek() && !pendingManualPageTurns.hasPending()) {
    aaRedrawPending.store(false, std::memory_order_release);
    LOG_DBG("AA", "redraw after cancel");
    requestUpdate();
  }
  // Only while the page whose image caches were built is still shown.
  if (imageCacheWorker.redraw.exchange(false) && !pendingManualPageTurns.hasPending() && section &&
      imageCacheWorker.spine == currentSpineIndex && imageCacheWorker.pageIndex == section->currentPage) {
    LOG_DBG("ERS", "Redrawing page with its new image caches");
    requestUpdate();
  }
  maybeStartHomeThumbWorker();
  bool rawTouchInput = false;
#if CROSSDINK_APP_CAP_TOUCH
  int touchDownX = 0;
  int touchDownY = 0;
  rawTouchInput = mappedInput.wasScreenTouchDown(touchDownX, touchDownY) || mappedInput.wasScreenTouchReleased();
#endif
  const bool rawReaderInput = mappedInput.wasAnyPressed() || mappedInput.wasAnyReleased() || rawTouchInput;

  if (quickActionsPopup.handleInput(mappedInput, [this] { requestUpdate(); })) return;
  if (!epub) {
    // Should never happen
    finish();
    return;
  }

#if CROSSDINK_APP_CAP_TOUCH
  if (handlePinchFontResize()) {
    // A live two-finger gesture is reader input, so background indexing yields
    // just as it does for a page turn or normal tap.
    backgroundBuildYieldForInput.store(true, std::memory_order_relaxed);
    return;
  }
#endif

  const auto touch = ReaderUtils::detectTouchPageTurn(renderer, mappedInput,
                                                      epub && ReaderUtils::isRtlBookLanguage(epub->getLanguage()));
  const int bottomTapHeight =
      SETTINGS.readerStatusBar(ReaderStatusBarPosition::Bottom).hidden ? 0
      : automaticPageTurnActive
          ? std::max(UITheme::getStatusBarHeight(renderer),
                     UITheme::getProgressBarHeight() + UITheme::getReaderStatusBarTextHeight(renderer))
          : UITheme::getStatusBarHeight(renderer);
  if (SETTINGS.tapToHideStatusBar && touch.tapped &&
      (ReaderUtils::isBottomStatusBarTap(renderer, touch.y, bottomTapHeight) ||
       ReaderUtils::isTopStatusBarTap(renderer, touch.y,
                                      UITheme::getReaderStatusBarHeight(ReaderStatusBarPosition::Top, renderer)))) {
    statusBarVisible = !statusBarVisible;
    requestUpdate();
    return;
  }
  // A popup selection suppresses the Confirm release that follows its press.
  // Read it once: wasReleased() consumes that suppression, and a second read
  // in this loop would otherwise turn the same release into a reader-menu open.
  const bool confirmReleased = mappedInput.wasReleased(MappedInputManager::Button::Confirm);
  const bool userInputPending = rawReaderInput || touch.tapped || touch.prev || touch.next;
  if (userInputPending) {
    // Do not tear down the parser: suspending here would write a partial cache and
    // make the next build replay from page 0. Yield until the requested render starts.
    backgroundBuildYieldForInput.store(true, std::memory_order_relaxed);
  }

  if (goHomeAfterBuildCancel.load(std::memory_order_relaxed) && !RenderLock::peek()) {
    goHomeAfterBuildCancel.store(false, std::memory_order_relaxed);
    sectionBuildCancelRequested.store(false, std::memory_order_relaxed);
    onGoHome();
    return;
  }

  // The end-of-book screen has no build to cancel; its menu owns a short Back press.
  const bool onEndOfBookScreen = currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount();
  if (RenderLock::peek() && !onEndOfBookScreen && !touch.prev && !touch.next &&
      mappedInput.wasReleased(MappedInputManager::Button::Back) &&
      mappedInput.getHeldTime() < ReaderUtils::GO_HOME_MS) {
    sectionBuildCancelRequested.store(true, std::memory_order_relaxed);
    goHomeAfterBuildCancel.store(true, std::memory_order_relaxed);
    cancelGrayscalePass("back");
    automaticPageTurnActive = false;
    LOG_DBG("ERS", "Back requested while EPUB indexing is busy; cancelling build");
    return;
  }

#if CROSSDINK_APP_CAP_TOUCH
  if (activeFootnotePreview && touch.tapped && !RenderLock::peek() &&
      TouchHeaderBackButton::wasTapped(mappedInput, renderer)) {
    restoreSavedPosition();
    return;
  }
#endif

  // A reopened partial resumes its extension build immediately.
  {
    RenderLock lock(*this, RenderLock::Mode::Try);
    if (lock.ownsLock() && backgroundBuildCanUsePageBuffer() &&
        !backgroundBuildYieldForInput.load(std::memory_order_relaxed) && section && !section->isBuilding() &&
        section->isPartial() && buildViewportWidth > 0 && !partialRebuildStartFailed &&
        !partialRebuildAbortedForLowMemory) {
      releaseGrayscaleStripScratch();
      if (backgroundSectionBuildHasHeap()) {
        const int renderFontId = activeSectionFontId != 0 ? activeSectionFontId : SETTINGS.getReaderFontId();
        const SectionBuildProfile profile = buildProfileForRenderMode(normalizeRenderMode(SETTINGS.epubRenderMode));
        const uint32_t loansBefore = renderer.frameBufferLoanCount();
        // The font prewarm runs on the build worker (backgroundBuildTick), not on the main loop.
        SectionBuildOptions buildOptions;
        buildOptions.deferAdvancePrewarm = true;
        const bool started = section->startBuild(
            readerRenderSpecForProfile(renderFontId, buildViewportWidth, buildViewportHeight, profile), buildOptions);
        invalidatePageBufferAfterBuild(loansBefore);
        if (!started) {
          partialRebuildStartFailed = true;
          LOG_ERR("ERS", "Failed to start deferred partial extension build");
          sectionCacheRepair.markFailed(currentSpineIndex);
        } else {
          LOG_DBG("ERS", "Reader near partial watermark (%d/%d), resuming extension build", section->currentPage,
                  section->pageCount);
        }
      }
    }
  }

  // Drive any in-progress section build forward one page per tick, off the page-turn critical
  // path, until the chapter is complete. Instant reopen comes from suspendBuild() persisting the
  // laid-out pages as a partial on exit.
  // Try the render mutex before inspecting section state; skip optional work
  // while rendering so input can be polled again without waiting for the lock.
  // sectionBuildWantsTick() is shared with skipLoopDelay(), so the loop only runs hot while a
  // tick can actually happen.
  // The ticks run on buildWorker (UI core); one inline tick stands in if it cannot start.
  joinBuildWorker(/*stop=*/false);
  {
    RenderLock lock(*this, RenderLock::Mode::Try);
    if (lock.ownsLock() && !buildWorker.task && !backgroundBuildYieldForInput.load(std::memory_order_relaxed)) {
      queueNextSectionBuild();
    }
    if (lock.ownsLock() && !buildWorker.task && !backgroundBuildYieldForInput.load(std::memory_order_relaxed) &&
        sectionBuildWantsTick()) {
      releaseGrayscaleStripScratch();
      if (backgroundSectionBuildHasHeap()) {
        constexpr uint32_t STACK_BYTES = 16384;
        buildWorker.stop.store(false);
        powerManager.beginBackgroundWork();
        if (!startPsramWorker(buildWorkerMain, "SectionBuild", STACK_BYTES, this, &buildWorker.task, TaskCores::kUi)) {
          buildWorker.task = nullptr;
          powerManager.endBackgroundWork();
          LOG_ERR("ERS", "Cannot start section build worker; building inline");
          // Runs here under RenderLock, where a framebuffer loan can blank the page.
          if (!backgroundBuildCanUsePageBuffer()) return;
          const uint32_t loansBefore = renderer.frameBufferLoanCount();
          const bool more = backgroundBuildTick();
          invalidatePageBufferAfterBuild(loansBefore);
          if (!more) return;
        }
      }
    }
  }

  // Auto Sync > At open: a remote position further on is applied only once confirmed.
  DocumentMatchMethod autoMethod = DocumentMatchMethod::FILENAME;
  const KOReaderProgress* autoRemote = section && !activeFootnotePreview && !onEndOfBookScreen
                                           ? kosync_auto::takePull(epub->getPath(), autoMethod)
                                           : nullptr;
  if (autoRemote) {
    static constexpr float SAME_PROGRESS_EPSILON = 0.001f;  // as Smart Sync
    float localPercent = 0.0f;
    uint16_t localBp = 0;
    {
      RenderLock lock(*this);  // calculateProgress() seeks the shared metadata cache file
      const int pages = section->estimatedTotalPages();
      const float intra = pages > 1 ? static_cast<float>(section->currentPage) / static_cast<float>(pages - 1) : 0.0f;
      localPercent = epub->calculateProgress(currentSpineIndex, intra);
      localBp = RecentBookProgress::basisPoints(*epub, currentSpineIndex, section->currentPage, pages);
    }
    LOG_INF("KOSync", "open pull: local=%.4f remote=%.4f device=%s", localPercent, autoRemote->percentage,
            autoRemote->device.c_str());
    // The KOSync badge: server at this page, or further on (behind: the close push decides).
    if (autoRemote->percentage - localPercent >= -SAME_PROGRESS_EPSILON) {
      RecentBookProgress::noteSynced(epub->getCachePath(), localBp,
                                     autoRemote->percentage - localPercent > SAME_PROGRESS_EPSILON,
                                     autoRemote->percentage);
    }
    if (autoRemote->percentage - localPercent > SAME_PROGRESS_EPSILON) {
      auto prompt =
          makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_KOREADER_SYNC), tr(STR_APPLY_REMOTE));
      if (prompt) {
        char note[24];
        snprintf(note, sizeof(note), "%.1f%% %s", autoRemote->percentage * 100.0f, autoRemote->device.c_str());
        prompt->setNote(tr(STR_REMOTE_LABEL), note);
        pauseReadingPaceTimer("kosync_prompt");
        startActivityForResult(std::move(prompt),
                               [this, remote = *autoRemote, autoMethod](const ActivityResult& result) {
                                 resumeReadingPaceTimer("kosync_prompt_return");
                                 if (!result.isCancelled) {
                                   clearPendingManualPageTurns(true, "kosync");
                                   RenderLock lock(*this);
                                   int totalPages = std::max(1, cachedChapterTotalPageCount);
                                   if (section) {
                                     totalPages = section->estimatedTotalPages();
                                     cacheCurrentSectionPosition();  // the fallback if the remote does not map
                                   }
                                   section.reset();  // mapping reads this chapter's section cache
                                   CrossPointPosition pos;
                                   if (KOReaderSyncActivity::mapRemoteProgress(epub, renderer, remote, autoMethod,
                                                                               currentSpineIndex, totalPages, pos)) {
                                     // As onEnter() restores saved progress.
                                     clearFootnotePreviewState();
                                     footnoteDepth = 0;
                                     pendingAnchor.clear();
                                     currentSpineIndex = pos.spineIndex;
                                     nextPageNumber = pos.pageNumber;
                                     cachedSpineIndex = currentSpineIndex;
                                     cachedChapterPageNumber = pos.pageNumber;
                                     cachedChapterTotalPageCount = std::max(pos.totalPages, pos.pageNumber + 1);
                                     cachedPageParagraphIndex = UINT16_MAX;
                                     cachedVisibleTextOffset.reset();
                                     pendingRelayoutReposition = pos.hasVisibleTextOffset;
                                     if (pos.hasVisibleTextOffset) cachedVisibleTextOffset = pos.visibleTextOffset;
                                     armReadingPaceWarmup("kosync_jump");
                                   } else {
                                     LOG_ERR("KOSync", "open pull: remote position does not map; re-optimize the EPUB");
                                   }
                                 }
                                 requestUpdate();
                               });
        return;
      }
    }
  }

  if (keptOffer && section && !activeFootnotePreview && !onEndOfBookScreen && offerKeptPosition()) return;

  if (completionPromptQueued) {
    completionPromptQueued = false;
    completionPromptShown = true;
    pauseReadingPaceTimer("completion_prompt");
    startActivityForResult(
        std::make_unique<ConfirmationActivity>(renderer, mappedInput, tr(STR_MARK_FINISHED_PROMPT_TITLE),
                                               tr(STR_MARK_FINISHED_PROMPT_BODY)),
        [this](const ActivityResult& result) {
          resumeReadingPaceTimer("completion_prompt_return");
          if (!result.isCancelled) {
            setBookCompleted(true);
            showCompletedFeedback(true);
          }
          requestUpdate();
        });
    return;
  }

  // Dismissing falls through: the button that clears a toast still turns the page.
  if (pendingBookmarkFeedback && transientFeedbackDismissed(bookmarkFeedbackShowTime)) {
    pendingBookmarkFeedback = false;
    requestUpdate();
  }
  if (pendingCompletedFeedback && transientFeedbackDismissed(completedFeedbackShowTime)) {
    pendingCompletedFeedback = false;
    requestUpdate();
  }
  if (pendingTiltPageTurnFeedback && transientFeedbackDismissed(tiltPageTurnFeedbackShowTime)) {
    pendingTiltPageTurnFeedback = false;
    homeButtonInReaderFeedback = false;
    requestUpdate();
  }
  if ((pendingRenderModeToast || pendingSafeModeToast) && (millis() - renderModeToastShowTime) >= Toast::DURATION_MS) {
    bool toastRegionRestored = false;
    if (renderModeToastRegionSaved) {
      if (RenderLock::peek()) {
        return;
      }
      RenderLock lock(*this);
      toastRegionRestored = restoreRenderModeToastRegion();
    }
    pendingRenderModeToast = false;
    pendingSafeModeToast = false;
    if (!toastRegionRestored) {
      requestUpdate();
    }
    return;
  }

  // End-of-Book screen reached (currentSpineIndex == spine count) means the book is
  // finished. Two independent finished-book features key off this same condition.
  const bool atEndOfBook = currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount();
  if (atEndOfBook) {
    clearPendingManualPageTurns(true, "end-of-book");
  } else {
    queuedEndOfBookKey = EndOfBookOptions::MenuKey::None;
  }

  // Paged back into the book: release the end screen app and its theme tokens.
  if (!atEndOfBook && endOfBookOptions) {
    RenderLock lock(*this);
    endOfBookOptions.reset();
    endOfBookMenuActive.store(false, std::memory_order_relaxed);
  }

  // The render task is asynchronous. Prepare suggestions before an input can
  // leave the reader and move this EPUB into /Read/, while still allocating
  // this UI state only when the end screen is reached. Skip while the render
  // task is busy (it loads the same menu before drawing it) so this loop keeps
  // polling buttons during the end-screen refresh instead of blocking on it.
  if (atEndOfBook && !RenderLock::peek()) {
    RenderLock lock(*this);
    if (!endOfBookOptions) {
      endOfBookOptions = makeUniqueNoThrow<EndOfBookOptions>(renderer);
      if (!endOfBookOptions) {
        LOG_ERR("ERS", "OOM: EndOfBookOptions (%u bytes)", static_cast<unsigned>(sizeof(EndOfBookOptions)));
      }
    }
    if (endOfBookOptions) {
      endOfBookOptions->loadOnce(epub->getPath());
      endOfBookMenuActive.store(endOfBookOptions->menuActive(), std::memory_order_relaxed);
      mappedInput.setMenuMode(endOfBookOptions->menuActive());
    }
  }

  // Drop this book from the Recent Books list; if the reader then pages back into the book,
  // re-add it. So removal only sticks if the reader leaves while still on the End-of-Book
  // screen. Acts only on the transition (guarded by recentsEntryRemoved), no per-frame writes.
  if (SETTINGS.removeReadBooksFromRecents) {
    if (atEndOfBook && !recentsEntryRemoved) {
      recentsEntryRemoved = RECENT_BOOKS.removeByPath(epub->getPath());
    } else if (!atEndOfBook && recentsEntryRemoved) {
      RECENT_BOOKS.addOrUpdateBook(epub->getPath(), epub->getTitle(), epub->getAuthor(), epub->getThumbBmpPath());
      recentsEntryRemoved = false;
    }
  }

  // Arm the move here so any exit path relocates the book into /Read/.
  // setBookCompleted() also arms this when the user marks a book finished before
  // the End-of-Book screen.
  if (atEndOfBook) {
    pendingReadFolderMove = SETTINGS.moveFinishedToReadFolder && !isInReadFolder(epub->getPath());
  } else if (!stats.isCompleted) {
    pendingReadFolderMove = false;
  }

  // The suggestion menu owns Confirm/Back/navigation before automatic page
  // turning and reader shortcuts. This keeps a hold from placing a bookmark
  // or opening dictionary selection behind the menu.
  if (atEndOfBook && RenderLock::peek() && !(endOfBookOptions && endOfBookOptions->loaded())) {
    // The render task is still loading the suggestions. Keep the first menu press
    // for the menu instead of letting it fall through to the plain end-screen
    // page-turn handling (which goes Home) or dropping it.
    const auto key = EndOfBookOptions::readMenuKey(mappedInput, confirmReleased);
    if (key != EndOfBookOptions::MenuKey::None && queuedEndOfBookKey == EndOfBookOptions::MenuKey::None) {
      queuedEndOfBookKey = key;
    }
    return;
  }
  const bool endOfBookMenuOpen = atEndOfBook && endOfBookOptions && endOfBookOptions->menuActive();
  if (!endOfBookMenuOpen) {
    queuedEndOfBookKey = EndOfBookOptions::MenuKey::None;
  }
  if (endOfBookMenuOpen != endOfBookHomeUnlocked) {
    endOfBookHomeUnlocked = endOfBookMenuOpen;
    mappedInput.setReaderTouchscreenOverride(endOfBookMenuOpen);
  }
  if (endOfBookMenuOpen) {
    longPressMenuHandled = false;
    lastPageTurnTime = millis();
    std::string openPath;
    const auto queuedKey = queuedEndOfBookKey;
    queuedEndOfBookKey = EndOfBookOptions::MenuKey::None;
    const auto menuAction = queuedKey != EndOfBookOptions::MenuKey::None
                                ? endOfBookOptions->applyMenuKey(queuedKey, &openPath)
                                : endOfBookOptions->handleMenuInput(mappedInput, confirmReleased, &openPath);
    switch (menuAction) {
      case EndOfBookOptions::Action::OpenBook:
        activityManager.goToReader(openPath);
        return;
      case EndOfBookOptions::Action::GoHome:
        onGoHome();
        return;
      case EndOfBookOptions::Action::LastPage:
        currentSpineIndex = std::max(epub->getSpineItemsCount() - 1, 0);
        nextPageNumber = 0;
        pendingPageJump = std::numeric_limits<uint16_t>::max();
        requestUpdate();
        return;
      case EndOfBookOptions::Action::Redraw:
        requestUpdate();
        return;
      case EndOfBookOptions::Action::None:
        break;
    }
  }

  if (automaticPageTurnActive && !endOfBookMenuOpen) {
    if (confirmReleased || (!touch.prev && !touch.next && mappedInput.wasReleased(MappedInputManager::Button::Back)) ||
        ReaderUtils::isTouchMenuGesture(mappedInput)) {
      automaticPageTurnActive = false;
      // updates chapter title space to indicate page turn disabled
      requestUpdate();
      return;
    }

    if (!section) {
      requestUpdate();
      return;
    }

    // Skips page turn if renderingMutex is busy
    if (RenderLock::peek()) {
      lastPageTurnTime = millis();
      return;
    }

    if ((millis() - lastPageTurnTime) >= pageTurnDuration) {
      pageTurn(true, "auto");
      return;
    }
  }

#if CROSSDINK_APP_CAP_TOUCH
  if (!atEndOfBook && touch.tapped && handleTouchFootnoteLink(touch.x, touch.y)) {
    return;
  }
#endif

  // Long-press Confirm: execute the configured reader action without opening the menu.
  // The end-of-book menu receives the same input first and keeps this shortcut inert.
  if (!endOfBookMenuOpen && longPressMenuHandled) {
    if (confirmReleased || !mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
      longPressMenuHandled = false;
    }
    return;
  }

  if (!endOfBookMenuOpen && confirmReleased) {
    if (SETTINGS.longPressMenuAction != CrossPointSettings::LONG_MENU_OFF &&
        mappedInput.getHeldTime() >= longPressMenuMs) {
      const auto action = static_cast<CrossPointSettings::LONG_PRESS_MENU_ACTION>(SETTINGS.longPressMenuAction);
      if (action == CrossPointSettings::LONG_MENU_LIBRARY || ReaderUtils::isNavigationLongPressAction(action))
        mappedInput.suppressNextConfirmRelease();
      executeReaderQuickAction(action);
      return;
    }
  }

  if (!endOfBookMenuOpen && SETTINGS.longPressMenuAction != CrossPointSettings::LONG_MENU_OFF &&
      mappedInput.isPressed(MappedInputManager::Button::Confirm) && mappedInput.getHeldTime() >= longPressMenuMs) {
    longPressMenuHandled = true;
    const auto action = static_cast<CrossPointSettings::LONG_PRESS_MENU_ACTION>(SETTINGS.longPressMenuAction);
    if (action == CrossPointSettings::LONG_MENU_LIBRARY || ReaderUtils::isNavigationLongPressAction(action))
      mappedInput.suppressNextConfirmRelease();
    executeReaderQuickAction(action);
    return;
  }

  // Enter reader menu activity.
  if (!endOfBookMenuOpen && (confirmReleased || ReaderUtils::isTouchMenuGesture(mappedInput))) {
    openReaderMenu();
  }

  if (!endOfBookMenuOpen && handleTouchDictionaryLookup()) {
    return;
  }

  if (longPressBackHandled) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        !mappedInput.isPressed(MappedInputManager::Button::Back)) {
      longPressBackHandled = false;
    }
    return;
  }

  if (!longPressBackHandled && mappedInput.isPressed(MappedInputManager::Button::Back) &&
      mappedInput.getHeldTime() >= ReaderUtils::GO_HOME_MS) {
    longPressBackHandled = true;
    const auto action = static_cast<CrossPointSettings::LONG_PRESS_MENU_ACTION>(SETTINGS.longPressBackAction);
    if (action == CrossPointSettings::LONG_MENU_CREATE_CLIPPING) {
      startClipSelection(nullptr, /*ignoreInitialBackRelease=*/true);
    } else {
      mappedInput.suppressNextBackRelease();
      executeReaderQuickAction(action, true, QuickLockTrigger::LongBack);
    }
    return;
  }

  // Short press BACK goes directly to home (or restores position if viewing footnote)
  if (!touch.prev && !touch.next && mappedInput.wasReleased(MappedInputManager::Button::Back) &&
      mappedInput.getHeldTime() < ReaderUtils::GO_HOME_MS) {
    if (footnoteDepth > 0) {
      restoreSavedPosition();
      return;
    }
    onGoHome();
    return;
  }

  const auto side = readerButtonShortcuts.update(mappedInput, millis());
  if (ReaderButtonShortcuts::shouldConsume(side, mappedInput)) {
    if (side.triggered) {
      if (side.longPress) {
        if (side.front)
          mappedInput.suppressNextFrontRelease(side.up ? MappedInputManager::Button::Left
                                                       : MappedInputManager::Button::Right);
        else
          mappedInput.suppressNextSideRelease(side.up ? MappedInputManager::Button::Up
                                                      : MappedInputManager::Button::Down);
      }
      switch (side.action) {
        case CrossPointSettings::SIDE_PREVIOUS_CHAPTER:
        case CrossPointSettings::SIDE_NEXT_CHAPTER: {
          const bool next = side.action == CrossPointSettings::SIDE_NEXT_CHAPTER;
          if (handleEndOfBookPageTurn(next)) break;
          clearPendingManualPageTurns(true, "chapter-skip");
          if (!next && isAtBookStart()) break;
          if (!side.front && !next && section && section->currentPage > 0) {
            section->currentPage = 0;
          } else {
            RenderLock lock(*this);
            nextPageNumber = 0;
            if (next)
              currentSpineIndex++;
            else if (currentSpineIndex > 0)
              currentSpineIndex--;
            section.reset();
          }
          requestUpdate();
          break;
        }
        case CrossPointSettings::SIDE_INCREASE_FONT:
        case CrossPointSettings::SIDE_DECREASE_FONT:
          if (ReaderUtils::changeReaderFontSizeWithFeedback(renderer,
                                                            side.action == CrossPointSettings::SIDE_INCREASE_FONT))
            reindexCurrentSection();
          break;
        case CrossPointSettings::SIDE_ROTATE_COUNTERCLOCKWISE:
        case CrossPointSettings::SIDE_ROTATE_CLOCKWISE:
          applyOrientation(ReaderUtils::rotatedOrientation(SETTINGS.orientation,
                                                           side.action == CrossPointSettings::SIDE_ROTATE_CLOCKWISE));
          requestUpdate();
          break;
        case CrossPointSettings::SIDE_ROTATE_FLIP:
          applyOrientation(ReaderUtils::flippedOrientation(SETTINGS.orientation));
          requestUpdate();
          break;
        case CrossPointSettings::IGNORE:
          break;
        default: {
          const auto action = static_cast<CrossPointSettings::SHORT_PWRBTN>(side.action);
          if (action == CrossPointSettings::QUICK_LOCK)
            handleGlobalPowerButtonAction(action, ReaderButtonShortcuts::quickLockTrigger(side));
          else if (!handleShortcutAction(action))
            handleGlobalPowerButtonAction(action);
          break;
        }
      }
    }
    // A consumed side release that queues no render must not leave indexing paused.
    if (!side.triggered && !drainPendingManualPageTurn() && !mappedInput.isPressed(MappedInputManager::Button::Up) &&
        !mappedInput.isPressed(MappedInputManager::Button::Down) &&
        !mappedInput.isPressed(MappedInputManager::Button::Left) &&
        !mappedInput.isPressed(MappedInputManager::Button::Right)) {
      backgroundBuildYieldForInput.store(false, std::memory_order_relaxed);
    }
    return;
  }

  if (consumeLongPowerButtonRelease()) {
    return;
  }
  if (executeShortPowerButtonAction()) {
    return;
  }
  if (executeLongPowerButtonAction()) {
    // Reader long-press actions execute while Power is still held. Consume its
    // later release so the app-wide shortcut dispatcher cannot run it again.
    mappedInput.suppressNextPowerRelease();
    return;
  }

  auto [prevTriggered, nextTriggered, fromSideBtn, fromTilt] = ReaderUtils::detectPageTurn(mappedInput);
  prevTriggered = prevTriggered || touch.prev;
  nextTriggered = nextTriggered || touch.next;
  const bool powerReleased = mappedInput.wasReleased(MappedInputManager::Button::Power);
  const bool shortPowerTurn = SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PAGE_TURN && powerReleased &&
                              mappedInput.getHeldTime() < SETTINGS.getPowerButtonLongPressDuration();
  const bool shortPowerPrevious = SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PREVIOUS_PAGE &&
                                  powerReleased &&
                                  mappedInput.getHeldTime() < SETTINGS.getPowerButtonLongPressDuration();
  const bool releasedLongPowerTurn = SETTINGS.longPwrBtn == CrossPointSettings::SHORT_PWRBTN::PAGE_TURN &&
                                     powerReleased &&
                                     mappedInput.getHeldTime() >= SETTINGS.getPowerButtonLongPressDuration();
  const bool releasedLongPowerPrevious = SETTINGS.longPwrBtn == CrossPointSettings::SHORT_PWRBTN::PREVIOUS_PAGE &&
                                         powerReleased &&
                                         mappedInput.getHeldTime() >= SETTINGS.getPowerButtonLongPressDuration();
  bool heldLongPowerTurn = false;
  if (SETTINGS.longPwrBtn == CrossPointSettings::SHORT_PWRBTN::PAGE_TURN && consumeLongPowerButtonHold()) {
    nextTriggered = true;
    fromSideBtn = false;
    fromTilt = false;
    heldLongPowerTurn = true;
  }
  if (SETTINGS.longPwrBtn == CrossPointSettings::SHORT_PWRBTN::PREVIOUS_PAGE && consumeLongPowerButtonHold()) {
    prevTriggered = true;
    fromSideBtn = false;
    fromTilt = false;
    heldLongPowerTurn = true;
  }
  prevTriggered = prevTriggered || shortPowerPrevious || releasedLongPowerPrevious;
  if (!prevTriggered && !nextTriggered) {
    if (drainPendingManualPageTurn()) {
      return;
    }
    idlePrewarmNextPage();
    return;
  }

  if (handleEndOfBookPageTurn(nextTriggered)) return;

  const bool fromTouch = touch.prev || touch.next;

  // No current section, attempt to rerender the book
  if (!section) {
    clearPendingManualPageTurns(true, "no-section");
    requestUpdate();
    return;
  }

  const char* pageTurnSource = fromTouch ? "touch" : (fromTilt ? "tilt" : (fromSideBtn ? "side" : "front"));
  if (shortPowerTurn || shortPowerPrevious || releasedLongPowerTurn || releasedLongPowerPrevious || heldLongPowerTurn) {
    pageTurnSource = "power";
  }
  requestManualPageTurn(!prevTriggered, pageTurnSource);
}

bool EpubReaderActivity::handleTwoFingerSwipeAction(const CrossPointSettings::TWO_FINGER_SWIPE_ACTION action) {
  if (!epub) return false;

  switch (action) {
    case CrossPointSettings::TWO_FINGER_SWIPE_SELECT_CHAPTER:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_SELECT_CHAPTER);
      return true;
    case CrossPointSettings::TWO_FINGER_SWIPE_INCREASE_FONT_SIZE:
      if (ReaderUtils::changeReaderFontSizeWithFeedback(renderer, /*larger=*/true, FontSizeStepMode::Clamp))
        reindexCurrentSection();
      return true;
    case CrossPointSettings::TWO_FINGER_SWIPE_DECREASE_FONT_SIZE:
      if (ReaderUtils::changeReaderFontSizeWithFeedback(renderer, /*larger=*/false, FontSizeStepMode::Clamp))
        reindexCurrentSection();
      return true;
    case CrossPointSettings::TWO_FINGER_SWIPE_NEXT_CHAPTER:
    case CrossPointSettings::TWO_FINGER_SWIPE_PREVIOUS_CHAPTER: {
      const int direction = action == CrossPointSettings::TWO_FINGER_SWIPE_NEXT_CHAPTER ? 1 : -1;
      int firstSpineIndex = currentSpineIndex;
      int lastSpineIndex = currentSpineIndex;
      epub->resolveChapterGroupRange(currentSpineIndex, firstSpineIndex, lastSpineIndex);
      int targetSpine = direction > 0 ? lastSpineIndex + 1 : firstSpineIndex - 1;
      if (direction < 0 && targetSpine >= 0) {
        int previousChapterFirstSpineIndex = targetSpine;
        int previousChapterLastSpineIndex = targetSpine;
        epub->resolveChapterGroupRange(targetSpine, previousChapterFirstSpineIndex, previousChapterLastSpineIndex);
        targetSpine = previousChapterFirstSpineIndex;
      }
      if (activeFootnotePreview || targetSpine < 0 || targetSpine >= epub->getSpineItemsCount()) return true;
      clearPendingManualPageTurns(true, "layout");
      {
        RenderLock lock(*this);
        nextPageNumber = 0;
        currentSpineIndex = targetSpine;
        section.reset();
      }
      armReadingPaceWarmup("two_finger_chapter");
      requestUpdate();
      return true;
    }
    default:
      return false;
  }
}

// Translate an absolute percent into a spine index plus a normalized position
// within that spine so we can jump after the section is loaded.
void EpubReaderActivity::jumpToPercent(float percent) {
  pageLoadRetryCount = 0;
  if (!epub) {
    return;
  }

  clearPendingManualPageTurns(true, "jump");

  // BookMetadataCache uses a shared seek-based FsFile for spine metadata lookups.
  // Hold the render/file mutex for the full jump calculation so menu-driven jumps
  // cannot race render/status-bar reads of the same cache file.
  RenderLock lock(*this);

  const size_t bookSize = epub->getBookSize();
  if (bookSize == 0) {
    return;
  }

  // Normalize input to 0-100 to avoid invalid jumps.
  percent = clampPercent(percent);

  int locationSpineIndex = 0;
  float locationSpineProgress = 0.0f;
  if (epub->resolveLocationPercentToSpineProgress(percent, locationSpineIndex, locationSpineProgress)) {
    clearFootnotePreviewState();
    currentSpineIndex = locationSpineIndex;
    pendingSpineProgress = locationSpineProgress;
    nextPageNumber = 0;
    pendingPercentJump = true;
    section.reset();
    armReadingPaceWarmup("percent_jump");
    return;
  }

  // Convert percent into a byte-like absolute position across the spine sizes.
  // Not a hot path (one user action), so a double intermediate is simplest and has
  // far more precision than a byte offset into a book needs.
  size_t targetSize = static_cast<size_t>(static_cast<double>(bookSize) * static_cast<double>(percent) / 100.0);
  if (percent >= 100.0f) {
    // Ensure the final percent lands inside the last spine item.
    targetSize = bookSize - 1;
  }

  const int spineCount = epub->getSpineItemsCount();
  if (spineCount == 0) {
    return;
  }

  const int targetSpineIndex =
      findSpineForSize(spineCount, targetSize, [this](int index) { return epub->getCumulativeSpineItemSize(index); });
  const size_t prevCumulative = targetSpineIndex > 0 ? epub->getCumulativeSpineItemSize(targetSpineIndex - 1) : 0;

  const size_t cumulative = epub->getCumulativeSpineItemSize(targetSpineIndex);
  const size_t spineSize = (cumulative > prevCumulative) ? (cumulative - prevCumulative) : 0;
  // Store a normalized position within the spine so it can be applied once loaded.
  pendingSpineProgress =
      (spineSize == 0) ? 0.0f : static_cast<float>(targetSize - prevCumulative) / static_cast<float>(spineSize);
  if (pendingSpineProgress < 0.0f) {
    pendingSpineProgress = 0.0f;
  } else if (pendingSpineProgress > 1.0f) {
    pendingSpineProgress = 1.0f;
  }

  // Reset state so render() reloads and repositions on the target spine.
  clearFootnotePreviewState();
  currentSpineIndex = targetSpineIndex;
  nextPageNumber = 0;
  pendingPercentJump = true;
  section.reset();
  armReadingPaceWarmup("percent_jump");
}

void EpubReaderActivity::jumpToStablePage(const uint32_t page) {
  pageLoadRetryCount = 0;
  if (!epub) return;

  clearPendingManualPageTurns(true, "jump");
  RenderLock lock(*this);

  int targetSpineIndex = 0;
  float targetSpineProgress = 0.0f;
  uint32_t targetSpineUnitOffset = 0;
  uint32_t targetSpineUnitCount = 0;
  bool targetUsesCharacters = false;
  if (!epub->resolveReferencePageTarget(page, targetSpineIndex, targetSpineProgress, targetSpineUnitOffset,
                                        targetSpineUnitCount, targetUsesCharacters)) {
    LOG_ERR("ERS", "Could not resolve stable page %lu", static_cast<unsigned long>(page));
    return;
  }

  clearFootnotePreviewState();
  currentSpineIndex = targetSpineIndex;
  pendingSpineProgress = targetSpineProgress;
  pendingReferenceUnitOffset = targetSpineUnitOffset;
  pendingReferenceUnitCount = targetSpineUnitCount;
  pendingReferenceUnitsAreCharacters = targetUsesCharacters;
  pendingResolvedReferencePage.reset();
  nextPageNumber = 0;
  pendingPercentJump = true;
  section.reset();
  armReadingPaceWarmup("stable_page_jump");
}

void EpubReaderActivity::handleClippingJump(const ClippingJumpResult& clipping) {
  clearPendingManualPageTurns(true, "clipping");
  RenderLock lock(*this);
  clearFootnotePreviewState();
  currentSpineIndex = clipping.spineIndex;
  pendingPageJump = clipping.page;
  pendingParagraphIndex = clipping.paragraphIndex;
  pendingClippingIndex = clipping.clippingIndex;
  section.reset();
  armReadingPaceWarmup("clipping_jump");
  pauseReadingPaceTimer("clipping_jump");
}

#if CROSSDINK_APP_CAP_TOUCH
bool EpubReaderActivity::handlePinchFontResize() {
  if (!SETTINGS.pinchFontResizeEnabled || !mappedInput.supportsMultiTouch()) {
    resetPinchFontGesture();
    return false;
  }

  int x1 = 0;
  int y1 = 0;
  int x2 = 0;
  int y2 = 0;
  if (!mappedInput.getTwoFingerTouch(x1, y1, x2, y2)) {
    resetPinchFontGesture();
    return false;
  }

  const auto action = pinchFontGesture.update(x1, y1, x2, y2);

  if (action == ReaderPinchGesture::Action::Increase) {
    mappedInput.suppressCurrentTouchContact();
    if (ReaderUtils::changeReaderFontSizeWithFeedback(renderer, /*larger=*/true, FontSizeStepMode::Clamp))
      reindexCurrentSection();
  } else if (action == ReaderPinchGesture::Action::Decrease) {
    mappedInput.suppressCurrentTouchContact();
    if (ReaderUtils::changeReaderFontSizeWithFeedback(renderer, /*larger=*/false, FontSizeStepMode::Clamp))
      reindexCurrentSection();
  }
  return true;
}

void EpubReaderActivity::resetPinchFontGesture() { pinchFontGesture.reset(); }
#endif

bool EpubReaderActivity::handleTwoFingerRotation(const bool clockwise) {
  applyOrientation(ReaderUtils::rotatedOrientation(SETTINGS.orientation, clockwise));
  requestUpdate();
  return true;
}

bool EpubReaderActivity::handleTouchDictionaryLookup() {
  if (!mappedInput.hasTouch() || RenderLock::peek() || activeFootnotePreview || !epub) {
    return false;
  }

  int touchX = 0;
  int touchY = 0;
  unsigned long heldMs = 0;
  if (!mappedInput.isScreenTouchTapCandidate(touchX, touchY, heldMs)) {
    touchDictionaryLookupHandled = false;
    return false;
  }
  if (touchDictionaryLookupHandled || heldMs < TOUCH_DICTIONARY_LOOKUP_HOLD_MS) {
    return false;
  }

  touchDictionaryLookupHandled = true;
  openWordSelect(/*framebufferContainsPage=*/true, touchX, touchY, /*autoLookupInitialWord=*/true);
  return true;
}

std::unique_ptr<Page> EpubReaderActivity::reloadDictionaryLookupPage(const int pageOffset) {
  if (!section || pageOffset < 0 || section->currentPage + pageOffset >= section->pageCount) return nullptr;
  // A Page is variable-sized and can reach tens of KB, so it must remain a
  // fallible heap object. It exists only while rebuilding the parent selection
  // or a rare full-screen modal background, then is released immediately.
  const int savedPage = section->currentPage;
  section->currentPage = savedPage + pageOffset;
  auto page = section->loadPageFromSectionFile();
  section->currentPage = savedPage;
  return page;
}

std::unique_ptr<Page> EpubReaderActivity::reloadDictionaryLookupPageCallback(void* context, const int pageOffset) {
  return static_cast<EpubReaderActivity*>(context)->reloadDictionaryLookupPage(pageOffset);
}

void EpubReaderActivity::openWordSelect(bool framebufferContainsPage, int initialTouchX, int initialTouchY,
                                        bool autoLookupInitialWord) {
  std::unique_ptr<Page> pageForLookup;
  ReaderViewportLayout layout{};
  std::string bookCachePath;
  std::string nextPageFirstWord;
  bool hasNextPageForLookup = false;

  {
    RenderLock lock(*this);
    framebufferContainsPage = framebufferContainsPage && !pageBufferStale.load(std::memory_order_relaxed);
    if (!section || !epub) {
      requestUpdate();
      return;
    }

    pageForLookup = section->loadPageFromSectionFile();
    if (!pageForLookup) {
      requestUpdate();
      return;
    }

    layout = computeReaderViewportLayout(renderer, automaticPageTurnActive);
    bookCachePath = epub->getCachePath();

    if (section->currentPage < section->pageCount - 1) {
      const int savedPage = section->currentPage;
      section->currentPage = savedPage + 1;
      auto nextPage = section->loadPageFromSectionFile();
      section->currentPage = savedPage;
      if (nextPage) {
        hasNextPageForLookup = true;
        const auto it = std::find_if(nextPage->elements.begin(), nextPage->elements.end(),
                                     [](const auto& element) { return element->getTag() == TAG_PageLine; });
        if (it != nextPage->elements.end()) {
          const auto* firstLine = static_cast<const PageLine*>(it->get());
          if (firstLine->getBlock() && !firstLine->getBlock()->isEmpty()) {
            nextPageFirstWord = firstLine->getBlock()->wordText(0);
          }
        }
      }
    }
  }

  pauseReadingPaceTimer("dictionary_lookup");
  const BookReaderSettingsData bookSettings = loadBookReaderSettingsFile(bookCachePath);
  // The activity outlives this call, so it must be heap-owned; make the fixed-size
  // object allocation fallible instead of aborting the firmware when memory is tight.
  auto wordSelect = makeUniqueNoThrow<DictionaryWordSelectActivity>(
      renderer, mappedInput, std::move(pageForLookup), layout.marginLeft, layout.marginTop, std::move(bookCachePath),
      std::move(nextPageFirstWord), hasNextPageForLookup, framebufferContainsPage, layout.marginBottom, initialTouchX,
      initialTouchY, autoLookupInitialWord, bookSettings.dictionarySdFontFamilyName,
      bookSettings.dictionaryFontPointSize, this, &EpubReaderActivity::reloadDictionaryLookupPageCallback);
  if (!wordSelect) {
    LOG_ERR("DICT", "OOM allocating DictionaryWordSelectActivity (%u bytes)",
            static_cast<unsigned>(sizeof(DictionaryWordSelectActivity)));
    resumeReadingPaceTimer("dictionary_lookup_alloc_failed");
    Toast::show(renderer, tr(STR_MEMORY_ERROR), ReaderUtils::readerForegroundBlack());
    requestUpdate();
    return;
  }
  startActivityForResult(std::move(wordSelect), [this](const ActivityResult& result) {
    if (const auto* request = std::get_if<DictionaryClippingRequest>(&result.data)) {
      resumeReadingPaceTimer("dictionary_lookup_to_clip");
      startClipSelection(request);
      return;
    }
    resumeReadingPaceTimer("dictionary_lookup_return");
    MemoryBudget::logHeapShape("dict.child_destroyed");
    // Dictionary lookup warms multiple SD-font styles and large definition glyph
    // sets. The child activity has been destroyed before this callback runs, so
    // release those renderer-owned caches before the reader rebuilds its page cache.
    releaseReaderSdFontCachesForLowMemory(renderer, "DICT", "dictionary lookup exit");
    MemoryBudget::logHeapShape("dict.after_font_release");
    pendingHeapShapeReaderRedrawStages.fetch_or(HEAP_SHAPE_REDRAW_DICT, std::memory_order_relaxed);
    requestUpdate();
  });
}

void EpubReaderActivity::onReaderMenuConfirm(EpubReaderMenuAction action, const bool returnToReaderMenu,
                                             const PendingOverlayResume* replacementResume) {
  switch (action) {
    case EpubReaderMenuAction::STATUS_BAR_SETTINGS: {
      auto statusBar = makeUniqueNoThrow<StatusBarSettingsActivity>(renderer, mappedInput, true,
                                                                    epub && epub->getReferencePageCount() > 0);
      if (!statusBar) {
        LOG_ERR("ERS", "Could not allocate status bar settings");
        requestUpdate();
        break;
      }
      beginGlobalSettingsEdit();
      startActivityForResult(std::move(statusBar), [this, returnToReaderMenu](const ActivityResult&) {
        saveGlobalSettingsPreservingBookOverrides();
        endGlobalSettingsEdit();
        if (returnToReaderMenu)
          openReaderMenu();
        else
          requestUpdate();
      });
      break;
    }
    case EpubReaderMenuAction::SEND_NEARBY_BOOK: {
      if (!epub) break;
      const int page = section ? section->currentPage : nextPageNumber;
      const int pageCount = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;
      if (!saveProgress(currentSpineIndex, page, pageCount)) {
        LOG_ERR("NBOOK", "Could not save EPUB progress before transfer");
        Toast::show(renderer, tr(STR_NEARBY_TRANSFER_PROGRESS_SAVE_FAILED), ReaderUtils::readerForegroundBlack());
        requestUpdate();
        break;
      }
      if (activityManager.goToNearbyBookSend(epub->getPath(), true) && replacementResume) {
        APP_STATE.setPendingOverlayResume(*replacementResume);
      }
      return;
    }
    case EpubReaderMenuAction::SELECT_CHAPTER: {
      int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
      {
        RenderLock lock(*this);
        if (section)
          tocIndex = section->getTocIndexForPage(section->currentPage);
        else if (pendingRelayoutReposition && cachedSpineIndex == currentSpineIndex && cachedTocIndex >= 0)
          tocIndex = cachedTocIndex;
      }
      const std::string path = epub->getPath();
      auto chapterSelection =
          makeUniqueNoThrow<EpubReaderChapterSelectionActivity>(renderer, mappedInput, epub, path, tocIndex);
      if (!chapterSelection) {
        LOG_ERR("ERE", "OOM: chapter selection activity");
        requestUpdate();
        break;
      }
      pauseReadingPaceTimer("chapter_selection");
      startActivityForResult(std::move(chapterSelection), [this, returnToReaderMenu](const ActivityResult& result) {
        if (!result.isCancelled) {
          const auto& chapterResult = std::get<ChapterResult>(result.data);
          RenderLock lock(*this);

          clearFootnotePreviewState();
          currentSpineIndex = chapterResult.spineIndex;

          // If anchor is not empty, it will be used later to calculate the page number.
          pendingAnchor = chapterResult.anchor;

          // Otherwise page 0 will be used.
          nextPageNumber = 0;

          section.reset();
          armReadingPaceWarmup("chapter_jump");
          pauseReadingPaceTimer("chapter_jump");
        } else if (returnToReaderMenu) {
          openReaderMenu();
        } else {
          requestUpdate();
        }
      });
      break;
    }
    case EpubReaderMenuAction::FOOTNOTES: {
      openFootnoteSelect(returnToReaderMenu);
      break;
    }
    case EpubReaderMenuAction::GO_TO_PERCENT: {
      float bookProgress = 0.0f;
      {
        // Serialize EPUB metadata/file access with the render task.
        RenderLock lock(*this);
        bookProgress = getCurrentBookProgressPercent();
      }
      pauseReadingPaceTimer("percent_selection");
      startActivityForResult(std::make_unique<EpubReaderPercentSelectionActivity>(renderer, mappedInput, bookProgress),
                             [this, returnToReaderMenu](const ActivityResult& result) {
                               if (!result.isCancelled) {
                                 jumpToPercent(std::get<PercentResult>(result.data).percent);
                               } else if (returnToReaderMenu) {
                                 openReaderMenu();
                               } else {
                                 requestUpdate();
                               }
                             });
      break;
    }
    case EpubReaderMenuAction::GO_TO_STABLE_PAGE: {
      uint32_t page = 0;
      uint32_t count = 0;
      {
        RenderLock lock(*this);
        count = epub ? epub->getReferencePageCount() : 0;
        if (count > 0 && section) {
          const int total = section->estimatedTotalPages();
          const float progress = total > 0 ? static_cast<float>(section->currentPage) / total : 0.0f;
          epub->resolveReferencePage(currentSpineIndex, progress, page, count);
        }
      }
      auto selector = makeUniqueNoThrow<EpubReaderPercentSelectionActivity>(renderer, mappedInput, page, count);
      if (!selector) {
        LOG_ERR("ERS", "Could not allocate stable page selector");
        requestUpdate();
        break;
      }
      pauseReadingPaceTimer("stable_page_selection");
      startActivityForResult(std::move(selector), [this, returnToReaderMenu](const ActivityResult& result) {
        if (!result.isCancelled) {
          jumpToStablePage(std::get<PageResult>(result.data).page);
        } else if (returnToReaderMenu) {
          openReaderMenu();
        } else {
          requestUpdate();
        }
      });
      break;
    }
    case EpubReaderMenuAction::DISPLAY_QR: {
      if (section && section->currentPage >= 0 && section->currentPage < section->pageCount) {
        auto p = section->loadPage(section->currentPage);
        if (p) {
          std::string fullText;
          for (const auto& el : p->elements) {
            if (el->getTag() == TAG_PageLine) {
              const auto& line = static_cast<const PageLine&>(*el);
              if (line.getBlock()) {
                const auto& block = *line.getBlock();
                for (uint16_t i = 0; i < block.wordCount(); ++i) {
                  if (!fullText.empty()) fullText += " ";
                  fullText += block.wordText(i);
                }
              }
            }
          }
          if (!fullText.empty()) {
            pauseReadingPaceTimer("qr_display");
            startActivityForResult(std::make_unique<QrDisplayActivity>(renderer, mappedInput, fullText),
                                   [this, returnToReaderMenu](const ActivityResult&) {
                                     if (returnToReaderMenu)
                                       openReaderMenu();
                                     else
                                       requestUpdate();
                                   });
            break;
          }
        }
      }
      // If no text or page loading failed, just close menu
      requestUpdate();
      break;
    }
    case EpubReaderMenuAction::SAVE_CLIPPING: {
      startClipSelection();
      break;
    }
    case EpubReaderMenuAction::LOOKUP: {
      openWordSelect(/*framebufferContainsPage=*/false);
      break;
    }
    case EpubReaderMenuAction::LOOKUP_HISTORY: {
      pauseReadingPaceTimer("lookup_history");
      const BookReaderSettingsData bookSettings = loadBookReaderSettingsFile(epub->getCachePath());
      startActivityForResult(std::make_unique<LookedUpWordsActivity>(renderer, mappedInput, epub->getCachePath(),
                                                                     bookSettings.dictionarySdFontFamilyName,
                                                                     bookSettings.dictionaryFontPointSize),
                             [this, returnToReaderMenu](const ActivityResult&) {
                               resumeReadingPaceTimer("lookup_history_return");
                               if (returnToReaderMenu)
                                 openReaderMenu();
                               else
                                 requestUpdate();
                             });
      break;
    }
    case EpubReaderMenuAction::SET_BOOK_DICTIONARY: {
      pauseReadingPaceTimer("dictionary_select");
      startActivityForResult(std::make_unique<DictionarySelectActivity>(renderer, mappedInput, epub->getCachePath()),
                             [this, returnToReaderMenu](const ActivityResult&) {
                               resumeReadingPaceTimer("dictionary_select_return");
                               if (returnToReaderMenu)
                                 openReaderMenu();
                               else
                                 requestUpdate();
                             });
      break;
    }
    case EpubReaderMenuAction::GO_HOME: {
      onGoHome();
      return;
    }
    case EpubReaderMenuAction::DELETE_STATS: {
      if (!statsTrackingActive) break;
      pauseReadingPaceTimer("delete_stats_confirm");
      startActivityForResult(std::make_unique<ConfirmationActivity>(renderer, mappedInput,
                                                                    confirmationHeading(StrId::STR_DELETE_BOOK_STATS),
                                                                    epub ? epub->getTitle() : std::string{}),
                             [this, returnToReaderMenu](const ActivityResult& result) {
                               bool statsDeleted = false;
                               if (!result.isCancelled) {
                                 {
                                   RenderLock lock(*this);
                                   if (epub) {
                                     statsDeleted = BookReadingStats::remove(epub->getCachePath());
                                     if (statsDeleted) {
                                       resetCurrentBookStatsAfterDelete();
                                     }
                                   }
                                 }
                                 if (statsDeleted) {
                                   Toast::show(renderer, tr(STR_BOOK_STATS_DELETED),
                                               ReaderUtils::readerForegroundBlack());
                                 } else {
                                   LOG_ERR("ERS", "Failed to delete book stats");
                                 }
                               }
                               resumeReadingPaceTimer("delete_stats_return");
                               if (result.isCancelled && returnToReaderMenu)
                                 openReaderMenu();
                               else
                                 requestUpdate();
                             });
      break;
    }
    case EpubReaderMenuAction::DELETE_CACHE: {
      pauseReadingPaceTimer("delete_cache_confirm");
      startActivityForResult(
          std::make_unique<ConfirmationActivity>(renderer, mappedInput, confirmationHeading(StrId::STR_DELETE_CACHE),
                                                 epub ? epub->getTitle() : std::string{}, true),
          [this, returnToReaderMenu](const ActivityResult& result) {
            if (result.isCancelled) {
              resumeReadingPaceTimer("delete_cache_cancel");
              if (returnToReaderMenu)
                openReaderMenu();
              else
                requestUpdate();
              return;
            }

            bool cacheDeleted = false;
            {
              RenderLock lock(*this);
              if (epub && section) {
                uint16_t backupSpine = currentSpineIndex;
                uint16_t backupPage = section->currentPage;
                const int backupPageCount = section->estimatedTotalPages();
                if (!saveProgress(backupSpine, backupPage, backupPageCount)) {
                  LOG_ERR("ERS", "Failed to save progress before cache clear");
                }
                ReaderExitSave::flushStats();  // held stats from the last close land first
                stats.save(epub->getCachePath());
                section.reset();
                cacheDeleted = clearBookCachePreservingUserState(epub->getPath());
                epub->setupCacheDir();
                if (cacheDeleted) {
                  Toast::show(renderer, tr(STR_BOOK_CACHE_DELETED), ReaderUtils::readerForegroundBlack());
                }
              }
            }
            if (!cacheDeleted) {
              LOG_ERR("ERS", "Failed to delete book cache");
            }
            onGoHome();
          });
      break;
    }
    case EpubReaderMenuAction::RESET_READING_PACE: {
      resetReadingPaceData();
      Toast::show(renderer, tr(STR_READING_PACE_RESET), ReaderUtils::readerForegroundBlack());
      requestUpdate();
      break;
    }
    case EpubReaderMenuAction::RESET_BOOK_READER_SETTINGS: {
      pauseReadingPaceTimer("reset_reader_settings_confirm");
      auto confirmation = makeUniqueNoThrow<ConfirmationActivity>(
          renderer, mappedInput, confirmationHeading(StrId::STR_RESET_BOOK_READER_SETTINGS),
          epub ? epub->getTitle() : std::string{}, true);
      if (!confirmation) {
        LOG_ERR("ERS", "Could not allocate reader settings reset confirmation");
        resumeReadingPaceTimer("reset_reader_settings_alloc_failed");
        if (returnToReaderMenu)
          openReaderMenu();
        else
          requestUpdate();
        break;
      }
      startActivityForResult(std::move(confirmation), [this, returnToReaderMenu](const ActivityResult& result) {
        if (result.isCancelled) {
          resumeReadingPaceTimer("reset_reader_settings_cancelled");
          if (returnToReaderMenu)
            openReaderMenu();
          else
            requestUpdate();
          return;
        }

        bool settingsReset = false;
        if (epub) {
          {
            // Locked first: a render between the join and the reload would start new
            // workers on the fonts about to be unloaded.
            RenderLock lock(*this);
            waitDrawAhead(/*publish=*/false);
            settingsReset = resetBookReaderSettings(epub->getPath());
            if (settingsReset) {
              if (section) prepareCurrentSectionForRelayout();
              applyReaderSettings(globalReaderSettingsBeforeBook);
              initialBookReaderSettings = ActiveBookReaderSettingsData{};
              loadBookReaderSettings();
              if (automaticPageTurnActive) {
                lastPageTurnTime = millis();
                pageTurnDuration = static_cast<unsigned long>(getAutoPageTurnIntervalSeconds()) * 1000UL;
              }
              ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
              section.reset();
              ensureReaderSdFontLoaded(renderer, epub.get());
              workerLaneMissFontId = 0;
              Toast::show(renderer, tr(STR_BOOK_READER_SETTINGS_RESET), ReaderUtils::readerForegroundBlack());
            }
          }

          if (!settingsReset) {
            LOG_ERR("ERS", "Failed to reset reader settings for current book");
          }
        } else {
          LOG_ERR("ERS", "Could not reset reader settings without an open book");
        }
        resumeReadingPaceTimer("reset_reader_settings_return");
        if (!settingsReset && returnToReaderMenu)
          openReaderMenu();
        else
          requestUpdate();
      });
      break;
    }
    case EpubReaderMenuAction::SCREENSHOT: {
      {
        RenderLock lock(*this);
        pendingScreenshot = true;
      }
      requestUpdate();
      break;
    }
    case EpubReaderMenuAction::READING_STATS: {
      if (!statsTrackingActive) break;
      // Include elapsed time from the current session in the display stats.
      BookReadingStats displayStats = stats;
      if (statsTrackingActive) {
        uint32_t currentPageSeconds = 0;
        displayStats.totalReadingSeconds = displayStats.totalReadingSeconds > UINT32_MAX - sessionReadingSeconds
                                               ? UINT32_MAX
                                               : displayStats.totalReadingSeconds + sessionReadingSeconds;
        if (currentPageReadingSecondsForStats(currentPageSeconds, "book_stats_preview")) {
          displayStats.totalReadingSeconds = displayStats.totalReadingSeconds > UINT32_MAX - currentPageSeconds
                                                 ? UINT32_MAX
                                                 : displayStats.totalReadingSeconds + currentPageSeconds;
        }
      }
      uint32_t estimatedTimeLeftSeconds = 0;
      const bool hasEstimatedTimeLeft = estimateTimeLeftSeconds(true, estimatedTimeLeftSeconds);
      displayStats.estimatedTimeLeftSeconds = hasEstimatedTimeLeft ? estimatedTimeLeftSeconds : 0;
      const bool hasSyncedStats = GlobalReadingStats::hasSyncedStats();
      const GlobalReadingStats displayAllDevicesStats =
          hasSyncedStats ? GlobalReadingStats::loadAggregated(globalStats) : GlobalReadingStats{};
      pauseReadingPaceTimer("book_stats");
      auto statsActivity =
          hasSyncedStats
              ? std::make_unique<BookStatsActivity>(renderer, mappedInput, epub->getTitle(), epub->getCachePath(),
                                                    displayStats, getCurrentBookProgressPercent(), hasEstimatedTimeLeft,
                                                    estimatedTimeLeftSeconds, globalStats, displayAllDevicesStats)
              : std::make_unique<BookStatsActivity>(renderer, mappedInput, epub->getTitle(), epub->getCachePath(),
                                                    displayStats, getCurrentBookProgressPercent(), hasEstimatedTimeLeft,
                                                    estimatedTimeLeftSeconds, globalStats);
      statsActivity->setSyncBookPath(epub->getPath());
      startActivityForResult(std::move(statsActivity), [this, returnToReaderMenu](const ActivityResult&) {
        handleBookStatsReturn(returnToReaderMenu);
      });
      break;
    }
    case EpubReaderMenuAction::TOGGLE_BOOK_STATS_TRACKING: {
      if (!epub || !SETTINGS.shouldTrackReadingStats()) break;
      const bool enabled = !bookStatsEnabled;
      if (!BookStatsTracking::setBookEnabled(epub->getCachePath(), enabled)) {
        const std::string error = std::string(tr(STR_TRACK_READING_STATS)) + " " + tr(STR_FAILED_LOWER);
        Toast::show(renderer, error.c_str(), ReaderUtils::readerForegroundBlack());
      }
      bookStatsEnabled = BookStatsTracking::isBookEnabled(epub->getCachePath());
      syncStatsTrackingState();
      requestUpdate();
      break;
    }
    case EpubReaderMenuAction::TOGGLE_COMPLETED: {
      const bool markCompleted = !stats.isCompleted;
      setBookCompleted(markCompleted);
      showCompletedFeedback(markCompleted);
      requestUpdate();
      break;
    }
    case EpubReaderMenuAction::SYNC: {
      if (!KOREADER_STORE.hasCredentials()) {
        pauseReadingPaceTimer("koreader_settings");
        // Authenticate / Sign Up there restart into network mode.
        saveProgressBeforeRestart();
        startActivityForResult(std::make_unique<KOReaderSettingsActivity>(renderer, mappedInput),
                               [this, returnToReaderMenu](const ActivityResult&) {
                                 resumeReadingPaceTimer("koreader_settings_return");
                                 saveGlobalSettingsPreservingBookOverrides();
                                 if (returnToReaderMenu)
                                   openReaderMenu();
                                 else
                                   requestUpdate();
                               });
      } else {
        // Persist current position so the reader resumes at the right page on return.
        // goToReader() depends on this file, so abort the sync if the write fails.
        const bool saved = saveReadingProgress();
        if (!saved) {
          LOG_ERR("KOSync", "Aborting sync because current progress could not be saved");
          pendingSyncSaveError = true;
          requestUpdate();
          return;
        }

        // ActivityManager owns this one-shot handoff across deferred reader teardown.
        auto restartActivity = makeUniqueNoThrow<KOReaderSyncActivity>(renderer, mappedInput, SETTINGS.orientation);
        if (!restartActivity) {
          LOG_ERR("KOSync", "OOM: restart handoff (free=%" PRIu32 " maxAlloc=%" PRIu32 ")", ESP.getFreeHeap(),
                  ESP.getMaxAllocHeap());
          Toast::show(renderer, tr(STR_KOREADER_SYNC_LOW_MEMORY), ReaderUtils::readerForegroundBlack());
          requestUpdate();
          break;
        }

        if (replacementResume) APP_STATE.setPendingOverlayResume(*replacementResume);
        pauseReadingPaceTimer("sync_progress");
        activityManager.replaceActivity(std::move(restartActivity));
      }
      break;
    }
    case EpubReaderMenuAction::NEARBY_POSITION_SYNC: {
      const int currentPage = section ? section->currentPage : nextPageNumber;
      const int totalPages = section ? section->estimatedTotalPages() : std::max(1, cachedChapterTotalPageCount);
      std::optional<uint16_t> paragraphIndex;
      std::optional<uint16_t> listItemIndex;
      if (section) {
        getSyncPageAnchors(*section, currentPage, paragraphIndex, listItemIndex);
      }

      CrossPointPosition localPos = {currentSpineIndex, currentPage, totalPages};
      if (section && currentPage >= 0 && currentPage < section->pageCount) {
        if (const auto offset = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(currentPage))) {
          localPos.visibleTextOffset = *offset;
          localPos.hasVisibleTextOffset = true;
        }
      }
      if (paragraphIndex.has_value()) {
        localPos.paragraphIndex = *paragraphIndex;
        localPos.hasParagraphIndex = true;
      }
      if (listItemIndex.has_value()) {
        localPos.liIndex = *listItemIndex;
        localPos.hasLiIndex = true;
      }
      const DocumentMatchMethod matchMethod = KOREADER_STORE.getMatchMethod();
      const PositionCoordinateSpace coordinateSpace = matchMethod == DocumentMatchMethod::FILENAME
                                                          ? PositionCoordinateSpace::SourceDocument
                                                          : PositionCoordinateSpace::CurrentDocument;
      KOReaderPosition localKoPos = ProgressMapper::toKOReader(epub, localPos, coordinateSpace);
      if (!localKoPos.valid) {
        LOG_ERR("NBPS", "Cannot resolve nearby sync position (needs re-optimization=%d)",
                localKoPos.needsReoptimization);
        Toast::show(renderer,
                    localKoPos.needsReoptimization ? tr(STR_SYNC_REOPTIMIZE_REQUIRED) : tr(STR_SYNC_FAILED_MSG),
                    ReaderUtils::readerForegroundBlack());
        requestUpdate();
        break;
      }
      const int tocIdx = epub->getTocIndexForSpineIndex(currentSpineIndex);
      std::string localChapterName = (tocIdx >= 0) ? epub->getTocItem(tocIdx).title : "";
      const std::string savedEpubPath = epub->getPath();

      if (!saveProgress(currentSpineIndex, currentPage, totalPages)) {
        LOG_ERR("NBPS", "Aborting nearby position sync because current progress could not be saved");
        pendingSyncSaveError = true;
        requestUpdate();
        return;
      }

      LOG_DBG("NBPS", "Releasing section for nearby position sync (heap before: %u)", (unsigned)ESP.getFreeHeap());
      {
        RenderLock lock(*this);
        if (section) {
          nextPageNumber = section->currentPage;
        }
        section.reset();
      }
      LOG_DBG("NBPS", "Section released for nearby position sync (heap after: %u)", (unsigned)ESP.getFreeHeap());

      auto syncActivity = makeUniqueNoThrow<NearbyBookPositionSyncActivity>(
          renderer, mappedInput, epub, savedEpubPath, currentSpineIndex, currentPage, totalPages, std::move(localKoPos),
          std::move(localChapterName), matchMethod, paragraphIndex, listItemIndex);
      if (!syncActivity) {
        LOG_ERR("NBPS", "OOM opening nearby position sync");
        requestUpdate();
        break;
      }
      if (replacementResume) APP_STATE.setPendingOverlayResume(*replacementResume);
      pauseReadingPaceTimer("nearby_position_sync");
      activityManager.replaceActivity(std::move(syncActivity));
      break;
    }
    case EpubReaderMenuAction::BOOKMARK_TOGGLE: {
      const int bookmarkPageCount = section ? section->estimatedTotalPages() : 0;
      if (activeFootnotePreview || !section || bookmarkPageCount == 0 || section->pageCount == 0) break;
      const uint16_t spine = static_cast<uint16_t>(currentSpineIndex);
      const float progress = static_cast<float>(section->currentPage) / static_cast<float>(bookmarkPageCount);

      if (BOOKMARKS.hasBookmarkForPage(spine, progress, bookmarkPageCount)) {
        BOOKMARKS.removeBookmarkForPage(spine, progress, bookmarkPageCount);
        bookmarkFeedbackType = BookmarkFeedbackType::Removed;
      } else {
        const char* chapterTitle = nullptr;
        std::string titleStr;
        const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
        if (tocIndex != -1) {
          titleStr = epub->getTocItem(tocIndex).title;
          chapterTitle = titleStr.c_str();
        }
        uint16_t paragraphIndex = UINT16_MAX;
        if (const auto pIdx = section->getParagraphIndexForPage(static_cast<uint16_t>(section->currentPage))) {
          paragraphIndex = *pIdx;
        }
        char snippet[BOOKMARK_SNIPPET_MAX] = {};
        if (auto page = section->loadPage(section->currentPage)) {
          buildBookmarkSnippet(*page, snippet, sizeof(snippet));
        }
        const auto addResult =
            BOOKMARKS.addBookmark(spine, progress, bookmarkPageCount, chapterTitle, paragraphIndex, snippet);
        bookmarkFeedbackType = (addResult == BookmarkStore::AddResult::Added) ? BookmarkFeedbackType::Added
                                                                              : BookmarkFeedbackType::LimitReached;
      }
      pendingBookmarkFeedback = true;
      bookmarkFeedbackShowTime = millis();
      requestUpdate();
      break;
    }
    case EpubReaderMenuAction::VIEW_BOOKMARKS: {
      pauseReadingPaceTimer("bookmark_list");
      startActivityForResult(
          std::make_unique<EpubReaderBookmarkListActivity>(renderer, mappedInput, BOOKMARKS.getBookmarks()),
          [this, returnToReaderMenu](const ActivityResult& result) {
            if (!result.isCancelled) {
              const auto& bm = std::get<BookmarkResult>(result.data);
              RenderLock lock(*this);
              clearFootnotePreviewState();
              if (section && currentSpineIndex == bm.spineIndex) {
                bool resolved = false;
                const uint16_t fallbackPage =
                    pageFromStoredProgress(bm.progress, static_cast<uint16_t>(section->estimatedTotalPages()));
                if (bm.paragraphIndex != UINT16_MAX) {
                  section->currentPage = resolveParagraphJumpPage(*section, bm.paragraphIndex, fallbackPage);
                  resolved = true;
                  LOG_DBG("ERS", "Resolved bookmark paragraph %u to page %d", bm.paragraphIndex, section->currentPage);
                }
                if (!resolved) {
                  section->currentPage = fallbackPage;
                }
                nextPageNumber = section->currentPage;
                pendingPercentJump = false;
                pendingParagraphIndex = UINT16_MAX;
              } else {
                currentSpineIndex = bm.spineIndex;
                pendingSpineProgress = bm.progress;
                pendingParagraphIndex = bm.paragraphIndex;
                pendingPercentJump = true;
                section.reset();
              }
              armReadingPaceWarmup("bookmark_jump");
              pauseReadingPaceTimer("bookmark_jump");
            } else {
              resumeReadingPaceTimer("bookmark_list_cancel");
              if (returnToReaderMenu) {
                openReaderMenu();
                return;
              }
            }
            requestUpdate();
          });
      break;
    }
    case EpubReaderMenuAction::VIEW_CLIPPINGS: {
      pauseReadingPaceTimer("clipping_list");
      startActivityForResult(std::make_unique<EpubReaderClippingListActivity>(renderer, mappedInput),
                             [this, returnToReaderMenu](const ActivityResult& result) {
                               if (!result.isCancelled) {
                                 const auto& clipping = std::get<ClippingJumpResult>(result.data);
                                 handleClippingJump(clipping);
                               } else {
                                 resumeReadingPaceTimer("clipping_list_cancel");
                                 if (returnToReaderMenu) {
                                   openReaderMenu();
                                   return;
                                 }
                               }
                               requestUpdate();
                             });
      break;
    }
    case EpubReaderMenuAction::DELETE_BOOKMARKS: {
      pauseReadingPaceTimer("delete_bookmarks_confirm");
      startActivityForResult(
          std::make_unique<ConfirmationActivity>(renderer, mappedInput,
                                                 confirmationHeading(StrId::STR_DELETE_BOOKMARKS),
                                                 epub ? epub->getTitle() : std::string{}),
          [this, returnToReaderMenu](const ActivityResult& result) {
            if (!result.isCancelled) {
              BOOKMARKS.clearAll();
            }
            resumeReadingPaceTimer(result.isCancelled ? "delete_bookmarks_cancel" : "delete_bookmarks_return");
            if (result.isCancelled && returnToReaderMenu)
              openReaderMenu();
            else
              requestUpdate();
          });
      break;
    }
    case EpubReaderMenuAction::AUTO_PAGE_TURN:
      openAutoPageTurnIntervalPicker(false, returnToReaderMenu);
      break;
    case EpubReaderMenuAction::CONTROLS_OPTIONS: {
      auto controls = makeUniqueNoThrow<ControlsOptionsActivity>(renderer, mappedInput);
      if (!controls) {
        LOG_ERR("ERS", "Could not allocate controls settings");
        requestUpdate();
        break;
      }
      beginGlobalSettingsEdit();
      startActivityForResult(std::move(controls), [this, returnToReaderMenu](const ActivityResult&) {
        endGlobalSettingsEdit();
        if (returnToReaderMenu)
          openReaderMenu();
        else
          requestUpdate();
      });
      break;
    }
    case EpubReaderMenuAction::ROTATE_SCREEN:
    case EpubReaderMenuAction::READER_OPTIONS:
      break;
  }
}

std::unique_ptr<Activity> EpubReaderActivity::createFrontlightReadingStatsActivity() {
  if (!statsTrackingActive) return {};
  if (!epub) return {};

  BookReadingStats displayStats = stats;
  if (statsTrackingActive) {
    displayStats.totalReadingSeconds = displayStats.totalReadingSeconds > UINT32_MAX - sessionReadingSeconds
                                           ? UINT32_MAX
                                           : displayStats.totalReadingSeconds + sessionReadingSeconds;
    uint32_t currentPageSeconds = 0;
    if (currentPageReadingSecondsForStats(currentPageSeconds, "frontlight_stats_preview")) {
      displayStats.totalReadingSeconds = displayStats.totalReadingSeconds > UINT32_MAX - currentPageSeconds
                                             ? UINT32_MAX
                                             : displayStats.totalReadingSeconds + currentPageSeconds;
    }
  }

  uint32_t estimatedTimeLeftSeconds = 0;
  const bool hasEstimatedTimeLeft = estimateTimeLeftSeconds(true, estimatedTimeLeftSeconds);
  displayStats.estimatedTimeLeftSeconds = hasEstimatedTimeLeft ? estimatedTimeLeftSeconds : 0;
  const bool hasSyncedStats = GlobalReadingStats::hasSyncedStats();
  auto statsActivity =
      hasSyncedStats
          ? makeUniqueNoThrow<BookStatsActivity>(renderer, mappedInput, epub->getTitle(), epub->getCachePath(),
                                                 displayStats, getCurrentBookProgressPercent(), hasEstimatedTimeLeft,
                                                 estimatedTimeLeftSeconds, globalStats,
                                                 GlobalReadingStats::loadAggregated(globalStats))
          : makeUniqueNoThrow<BookStatsActivity>(renderer, mappedInput, epub->getTitle(), epub->getCachePath(),
                                                 displayStats, getCurrentBookProgressPercent(), hasEstimatedTimeLeft,
                                                 estimatedTimeLeftSeconds, globalStats);
  if (statsActivity) statsActivity->setSyncBookPath(epub->getPath());
  return statsActivity;
}

bool EpubReaderActivity::getFrontlightPanelBookDetails(FrontlightPanelBookDetails& details) {
  RenderLock lock(*this);
  if (!epub) return false;

  details.title = epub->getTitle();
  details.author = epub->getAuthor();
  // A footnote preview moves the spine to the notes file; don't title it as a chapter.
  details.chapter = activeFootnotePreview ? std::string{} : currentChapterTitle();
  details.progressPercent = clampPercent(static_cast<int>(getCurrentBookProgressPercent() + 0.5f));
  int chapterPage = section ? section->currentPage + 1 : 0;
  int chapterPageCount = section ? section->estimatedTotalPages() : 0;
  bool chapterPageCountEstimated = section && (section->isBuilding() || section->isPartial());
  if (section && !activeFootnotePreview) {
    float chapterProgress = 0.0f;
    resolveChapterGroupPageProgress(chapterPage, chapterPageCount, chapterProgress, chapterPageCountEstimated);
  }
  details.chapterPage = static_cast<uint32_t>(chapterPage);
  details.chapterPageCount = static_cast<uint32_t>(chapterPageCount);
  details.chapterPageCountEstimated = chapterPageCountEstimated;
  return true;
}

std::string EpubReaderActivity::currentChapterTitle() const {
  if (!epub) return {};
  int titleSpineIndex = currentSpineIndex;
  int groupLastSpineIndex = currentSpineIndex;
  epub->resolveChapterGroupRange(currentSpineIndex, titleSpineIndex, groupLastSpineIndex);
  const int tocIndex = epub->getTocIndexForSpineIndex(titleSpineIndex);
  if (tocIndex < 0 || tocIndex >= epub->getTocItemsCount()) return {};
  return epub->getTocItem(tocIndex).title;
}

void EpubReaderActivity::onFrontlightPanelOpened() {
  clearPendingManualPageTurns(true, "frontlight");
  pauseReadingPaceTimer("frontlight_panel");
  // The panel leads to Settings, whose update and font downloads restart the device.
  saveProgressBeforeRestart();
  globalStatsResetRevisionAtPanelOpen = GlobalReadingStats::localResetRevision();
  ttfRenderGenerationAtPanelOpen = sdFontSystem.scalableRenderOptionsGeneration();
}

void EpubReaderActivity::onFrontlightPanelClosed() {
  // Keep live counters: the drawer stats screen may have saved a preview that
  // already includes the pending session.
  if (epub) importBookStatsEdits(stats, BookReadingStats::load(epub->getCachePath()));
  refreshGlobalStatsAfterOverlay(globalStats, globalStatsResetRevisionAtPanelOpen);
  // A shortcut can unwind the drawer without its result, so detect TTF reloads
  // directly instead of relying only on FrontlightPanelResult.
  if (sdFontSystem.scalableRenderOptionsGeneration() != ttfRenderGenerationAtPanelOpen) {
    pendingTtfRenderRelayout = true;
  }
  resumeReadingPaceTimer("frontlight_panel_return");
  requestUpdate();
}

void EpubReaderActivity::relayoutAfterTtfRenderChange() {
  pendingTtfRenderRelayout = false;
  clearPendingManualPageTurns(true, "frontlight");
  // Locked first: a render between the join and the reload would start new
  // workers on the fonts about to be unloaded.
  RenderLock lock(*this);
  waitDrawAhead(/*publish=*/false);
  ensureReaderSdFontLoaded(renderer, epub.get());
  workerLaneMissFontId = 0;
  prepareCurrentSectionForRelayout();
  section.reset();
}

bool EpubReaderActivity::handleFrontlightPanelResult(const FrontlightPanelResult& result) {
  if (!epub) return false;
  bool handled = false;
  if (result.ttfRenderingChanged || pendingTtfRenderRelayout) {
    relayoutAfterTtfRenderChange();
    handled = true;
  }
  if (result.action == FrontlightPanelAction::None) return handled;
  if (result.action != FrontlightPanelAction::SyncProgress &&
      result.action != FrontlightPanelAction::NearbyPositionSync &&
      result.action != FrontlightPanelAction::SendNearbyBook) {
    return false;
  }

  PendingOverlayResume resume;
  resume.origin = PendingOverlayOrigin::Reader;
  resume.overlay = PendingOverlayType::FrontlightDrawer;
  resume.selectedIndex = result.state.selectedAction;
  resume.bookPath = epub->getPath();
  if (result.action == FrontlightPanelAction::SyncProgress) {
    if (!KOREADER_STORE.hasCredentials()) return startGlobalSyncProgress();
    resume.readerOrientation = SETTINGS.orientation;
    resume.preserveReaderOrientation = true;
    // Use the reader's save-and-handoff path; a direct network restart skips onExit().
    onReaderMenuConfirm(EpubReaderMenuAction::SYNC, false, &resume);
    return true;
  }
  if (result.action == FrontlightPanelAction::NearbyPositionSync) {
    onReaderMenuConfirm(EpubReaderMenuAction::NEARBY_POSITION_SYNC, false, &resume);
    return true;
  }
  if (!activityManager.goToNearbyBookSend(epub->getPath(), true)) return false;
  APP_STATE.setPendingOverlayResume(std::move(resume));
  return true;
}

bool EpubReaderActivity::handleExternalReaderMenuAction(const uint8_t action) {
  if (action != static_cast<uint8_t>(EpubReaderMenuAction::NEARBY_POSITION_SYNC)) return false;
  onReaderMenuConfirm(EpubReaderMenuAction::NEARBY_POSITION_SYNC);
  return true;
}

bool EpubReaderActivity::restorePendingOverlay(const PendingOverlayResume& resume) {
  if (!epub || resume.overlay != PendingOverlayType::ReaderDrawer || resume.bookPath != epub->getPath()) return false;
  touchReaderDrawerState.tab =
      static_cast<ReaderDrawerTab>(std::min<uint8_t>(resume.tab, static_cast<uint8_t>(ReaderDrawerTab::Count) - 1));
  touchReaderDrawerState.pane = static_cast<ReaderDrawerPane>(resume.pane);
  touchReaderDrawerState.selectedIndex = resume.selectedIndex;
  restoreReaderDrawerScroll(touchReaderDrawerState, resume.scrollPosition);
  openReaderMenu();
  return true;
}

void EpubReaderActivity::reindexCurrentSection() {
  clearPendingManualPageTurns(true, "reindex");
  const bool restorePreviewPosition = activeFootnotePreview;
  {
    RenderLock lock(*this);
    // Saving releases the incremental parser's SD handle. Serialize that close
    // with parseStep() so the render task cannot read a just-closed HalFile.
    saveCurrentBookReaderSettings();
    waitDrawAhead(/*publish=*/false);
    ensureReaderSdFontLoaded(renderer, epub.get());
    workerLaneMissFontId = 0;
    if (!restorePreviewPosition) {
      GUI.drawPopup(renderer, tr(STR_INDEXING));
      prepareCurrentSectionForRelayout();
      section.reset();
      // The newly selected SD font can still hold glyph and advance-table caches from
      // the previous page. Release them before the relayout so the parser gets a
      // contiguous allocation window instead of reporting a memory failure as an
      // invalid book. The renderer reloads the active font lazily while parsing.
      releaseReaderSdFontCachesForLowMemory(renderer, "ERS", "reader setting reindex");
    }
  }
  if (restorePreviewPosition) {
    restoreSavedPosition();
    return;
  }
  requestUpdate();
}

void EpubReaderActivity::openFileTransfer() {
  clearPendingManualPageTurns(true, "network");
  pauseReadingPaceTimer("file_transfer");
  {
    RenderLock lock(*this);  // same race as saveProgressBeforeRestart()
    if (epub && section) {
      saveProgress(currentSpineIndex, section->currentPage, section->estimatedTotalPages());
    }
  }

  activityManager.goToFileTransfer(epub ? epub->getPath() : std::string{});
}

void EpubReaderActivity::openAutoPageTurnIntervalPicker(const bool ignoreInitialConfirmRelease,
                                                        const bool returnToReaderMenu) {
  clearPendingManualPageTurns(true, "menu");
  pauseReadingPaceTimer("auto_turn_interval");
  startActivityForResult(
      std::make_unique<IntervalSelectionActivity>(
          renderer, mappedInput, "EpubReaderAutoPageTurnInterval", StrId::STR_AUTO_TURN_INTERVAL_SECONDS,
          getAutoPageTurnIntervalSeconds(), MIN_AUTO_PAGE_TURN_INTERVAL_S, MAX_AUTO_PAGE_TURN_INTERVAL_S, 1, 5,
          StrId::STR_NONE_OPT, /*readerActivity=*/true,
          /*allowPowerAsConfirm=*/true, ignoreInitialConfirmRelease,
          /*showPercentValue=*/false, StrId::STR_NONE_OPT,
          /*overrideDisabledReaderTouchscreen=*/true,
          /*showTouchHeaderBackButton=*/false, /*valueFormatter=*/nullptr, /*tapStep=*/5),
      [this, returnToReaderMenu](const ActivityResult& result) {
        if (!result.isCancelled) {
          setAutoPageTurnIntervalSeconds(static_cast<uint16_t>(std::get<IntervalResult>(result.data).value));
        } else {
          resumeReadingPaceTimer("auto_turn_interval_cancel");
        }
        if (returnToReaderMenu)
          openReaderMenu();
        else
          requestUpdate();
      });
}

void EpubReaderActivity::startClipSelection(const DictionaryClippingRequest* dictionaryRequest,
                                            const bool ignoreInitialBackRelease) {
  if (!section || !epub) {
    requestUpdate();
    return;
  }

  ReaderViewportLayout layout{};
  ClipWordStore wordStore;
  int readerFontId = 0;
  int startPage = 0;
  std::string bookTitle;
  std::string author;
  std::string chapterTitle;
  std::unique_ptr<ClipAdvanceCollector> advanceCollector;
  uint8_t clipAdvanceCapLoggedStyles = 0;
  uint32_t clippingLayoutSignature = 0;

  MemoryBudget::logHeapShape("clip.before");

  {
    RenderLock lock(*this);
    if (!section || !epub) {
      requestUpdate();
      return;
    }

    clippingLayoutSignature = clippingWordLayoutSignature(section->layoutSignature());
    layout = computeReaderViewportLayout(renderer, automaticPageTurnActive);
    readerFontId = activeSectionFontId > 0 ? activeSectionFontId : SETTINGS.getReaderFontId();
    startPage = section->currentPage;
    if (renderer.isSdCardFont(readerFontId)) {
      // Four 256-entry buckets (~4.2 KB plus reusable RTL strings) cannot fit
      // on the reader task stack. They live only while clipping pages are scanned.
      advanceCollector = makeUniqueNoThrow<ClipAdvanceCollector>();
      if (!advanceCollector) {
        LOG_ERR("CLIP", "OOM: clipping advance collector (%u bytes)",
                static_cast<unsigned>(sizeof(ClipAdvanceCollector)));
        section->currentPage = startPage;
        Toast::show(renderer, tr(STR_MEMORY_ERROR), ReaderUtils::readerForegroundBlack());
        requestUpdate();
        return;
      }
    }
    const int lineHeight = renderer.getLineHeight(readerFontId);
    const int pagesToLoad = std::min(3, section->pageCount - startPage);
    static constexpr size_t MAX_CLIP_SELECTION_WORDS = 240;
    static constexpr uint32_t CLIP_SELECTION_WORD_RESERVE_HEADROOM = 16U * 1024U;
    static constexpr size_t CLIP_SELECTION_INITIAL_TEXT_RESERVE = 4U * 1024U;
    // Page density varies with font size and layout. Keep the fixed memory cap,
    // but do not mistake the old 80-words-per-page reserve estimate for a limit.
    const size_t maxSelectableWords = pagesToLoad > 0 ? MAX_CLIP_SELECTION_WORDS : 0;
    const uint32_t wordReserveBytes = static_cast<uint32_t>(maxSelectableWords * sizeof(WordRef));
    const auto heapBeforeWords = MemoryBudget::snapshot();
    if (heapBeforeWords.maxAllocHeap < wordReserveBytes + CLIP_SELECTION_WORD_RESERVE_HEADROOM) {
      LOG_ERR("CLIP", "Low heap for clipping selection (%lu free, %lu max alloc, need block %lu); skipping",
              heapBeforeWords.freeHeap, heapBeforeWords.maxAllocHeap,
              wordReserveBytes + CLIP_SELECTION_WORD_RESERVE_HEADROOM);
      section->currentPage = startPage;
      requestUpdate();
      return;
    }
    wordStore.words.reserve(maxSelectableWords);
    wordStore.textPool.reserve(CLIP_SELECTION_INITIAL_TEXT_RESERVE);
    bool wordLimitLogged = false;
    bool textPoolLimitLogged = false;
    bool textPoolFull = false;

    for (int pageIdx = 0; pageIdx < pagesToLoad; ++pageIdx) {
      if (textPoolFull) break;
      section->currentPage = startPage + pageIdx;
      auto page = section->loadPage(section->currentPage);
      if (!page) break;

      if (advanceCollector) {
        advanceCollector->reset();
        forEachPageTextLine(*page, [&](const PageTextLine& line) {
          const auto& block = *line.block;
          for (uint16_t i = 0; i < block.wordCount(); ++i) {
            const uint8_t style = static_cast<uint8_t>(block.wordStyle(i)) & 0x03;
            const char* wordText = block.wordText(i);
            advanceCollector->addLogicalText(style, wordText);
            if ((advanceCollector->truncatedStyles & static_cast<uint8_t>(1U << style)) == 0) {
              if (renderer.collectSdCardFontShapedRtlCodepoints(
                      wordText, advanceCollector->codepoints[style], advanceCollector->counts[style],
                      CLIP_ADVANCE_CODEPOINT_CAPACITY, advanceCollector->rtlTokenScratch,
                      advanceCollector->rtlVisualScratch)) {
                advanceCollector->truncatedStyles |= static_cast<uint8_t>(1U << style);
              }
            }
          }
          return true;
        });
        for (uint8_t style = 0; style < ClipAdvanceCollector::STYLE_COUNT; ++style) {
          if ((advanceCollector->truncatedStyles & static_cast<uint8_t>(1U << style)) &&
              (clipAdvanceCapLoggedStyles & static_cast<uint8_t>(1U << style)) == 0) {
            LOG_ERR("CLIP", "SD-font advance bucket cap hit for style %u; using glyph-miss fallback", style);
            clipAdvanceCapLoggedStyles |= static_cast<uint8_t>(1U << style);
          }
          if (advanceCollector->counts[style] > 0) {
            renderer.ensureSdCardFontReady(readerFontId, advanceCollector->codepoints[style],
                                           advanceCollector->counts[style], false, false,
                                           static_cast<uint8_t>(1U << style));
          }
        }
        MemoryBudget::logHeapShape("clip.after_advance_batch");
      }

      // The pool keeps each word NUL-terminated, so estimate the page once
      // and grow once before collecting it instead of reallocating per word.
      // If the current page alone exceeds the selection cap, retain a bounded
      // window around its middle instead of the leading words. That keeps the
      // initial cursor aligned with button-driven dictionary selection.
      size_t pageTextBytes = 0;
      const size_t remainingWords = maxSelectableWords - wordStore.words.size();
      size_t pageSelectableWords = 0;
      forEachPageTextLine(*page, [&](const PageTextLine& line) {
        const auto& block = *line.block;
        for (uint16_t i = 0; i < block.wordCount(); ++i) {
          const char* wordText = block.wordText(i);
          if (!hasVisibleWordText(wordText)) continue;
          if (pageWordGeometry(renderer, readerFontId, line, block, i).width > 0) ++pageSelectableWords;
        }
        return true;
      });
      size_t firstWordToKeep = 0;
      size_t wordsToKeep = 0;
      if (dictionaryRequest) {
        // Dictionary requests name stable page-local word ordinals. Retain the
        // requested interval instead of the leading page words, so a dense
        // first page cannot evict a valid endpoint on the following page.
        const bool pageIsInRequestedRange =
            pageIdx >= dictionaryRequest->firstPageOffset && pageIdx <= dictionaryRequest->lastPageOffset;
        if (pageIsInRequestedRange) {
          firstWordToKeep = pageIdx == dictionaryRequest->firstPageOffset ? dictionaryRequest->firstPageWordOrdinal : 0;
          const size_t endWordExclusive = pageIdx == dictionaryRequest->lastPageOffset
                                              ? static_cast<size_t>(dictionaryRequest->lastPageWordOrdinal) + 1U
                                              : pageSelectableWords;
          if (firstWordToKeep < pageSelectableWords && firstWordToKeep < endWordExclusive) {
            const size_t requestedWords = std::min(endWordExclusive, pageSelectableWords) - firstWordToKeep;
            wordsToKeep = std::min(remainingWords, requestedWords);
          }
        }
      } else {
        firstWordToKeep =
            pageIdx == 0 && pageSelectableWords > remainingWords ? (pageSelectableWords - remainingWords) / 2 : 0;
        wordsToKeep = std::min(remainingWords, pageSelectableWords - firstWordToKeep);
      }
      size_t selectableWordIndex = 0;
      size_t estimatedWords = 0;
      forEachPageTextLine(*page, [&](const PageTextLine& line) {
        if (estimatedWords >= wordsToKeep) return false;
        const auto& block = *line.block;
        for (uint16_t i = 0; i < block.wordCount() && estimatedWords < wordsToKeep; ++i) {
          const char* wordText = block.wordText(i);
          if (!hasVisibleWordText(wordText)) continue;
          if (pageWordGeometry(renderer, readerFontId, line, block, i).width <= 0) continue;
          if (selectableWordIndex++ < firstWordToKeep) continue;

          const size_t wordBytes = strlen(wordText) + 1;
          if (wordBytes > ClipWordStore::MAX_TEXT_POOL_BYTES - pageTextBytes) {
            pageTextBytes = ClipWordStore::MAX_TEXT_POOL_BYTES;
            break;
          }
          pageTextBytes += wordBytes;
          estimatedWords++;
        }
        return estimatedWords < wordsToKeep;
      });
      const size_t remainingTextBytes = ClipWordStore::MAX_TEXT_POOL_BYTES - wordStore.textPool.size();
      wordStore.textPool.reserve(wordStore.textPool.size() + std::min(pageTextBytes, remainingTextBytes));

      size_t pageWordIndex = 0;
      forEachPageTextLine(*page, [&](const PageTextLine& line) {
        if (textPoolFull) return false;
        const auto& block = *line.block;
        const uint16_t count = block.wordCount();
        for (uint16_t i = 0; i < count; ++i) {
          const char* wordText = block.wordText(i);
          if (!hasVisibleWordText(wordText)) continue;

          const auto textStyle = static_cast<EpdFontFamily::Style>(block.wordStyle(i) & ~EpdFontFamily::UNDERLINE);
          const PageWordGeometry geometry = pageWordGeometry(renderer, readerFontId, line, block, i);
          if (geometry.width <= 0) continue;
          const size_t wordIndexOnPage = pageWordIndex++;
          if (wordIndexOnPage < firstWordToKeep) continue;
          if (wordIndexOnPage >= firstWordToKeep + wordsToKeep) break;
          if (wordStore.words.size() >= maxSelectableWords) {
            if (!wordLimitLogged) {
              LOG_ERR("CLIP", "Selectable word cap hit (%u words); clipping range truncated",
                      static_cast<unsigned>(maxSelectableWords));
              wordLimitLogged = true;
            }
            break;
          }

          WordRef word;
          word.x = layout.marginLeft + line.xPos + geometry.xOffset;
          word.y = layout.marginTop + line.yPos;
          word.w = geometry.width;
          word.h = line.lineHeight > 0 ? line.lineHeight : lineHeight;
          word.pageIdx = pageIdx;
          word.pageWordIndex = static_cast<uint16_t>(wordIndexOnPage);
          word.tableSelection = line.tableSelection;
          const auto source = block.wordSourceRange(i);
          word.sourceStart = source.start;
          word.sourceEnd = source.end;
          if (!wordStore.appendText(word, wordText)) {
            if (!textPoolLimitLogged) {
              LOG_ERR("CLIP", "Selectable text pool reached its 64 KB limit; clipping range truncated");
              textPoolLimitLogged = true;
            }
            textPoolFull = true;
            break;
          }
          word.style = textStyle;
          word.endsWithInsertedHyphen = block.wordEndsWithInsertedHyphen(i);
          word.lineIsRtl = block.getBlockStyle().isRtl;
          wordStore.words.push_back(word);
        }
        return !textPoolFull && wordStore.words.size() < maxSelectableWords;
      });
      MemoryBudget::logHeapShape("clip.after_word_store");
    }

    section->currentPage = startPage;

    auto endsWithHyphen = [&wordStore](const WordRef& word) {
      const char* text = wordStore.text(word);
      return word.textLength > 0 && text[word.textLength - 1] == '-';
    };
    const int indentThreshold = renderer.getLineHeight(readerFontId) / 2;
    int previousLineFirstIdx = -1;
    for (int i = 0; i < static_cast<int>(wordStore.words.size()); ++i) {
      const bool newLine = i == 0 || wordStore.words[i].pageIdx != wordStore.words[i - 1].pageIdx ||
                           wordStore.words[i].y != wordStore.words[i - 1].y;
      if (!newLine) continue;

      const bool byEmSpace = hasEmSpacePrefix(wordStore.text(wordStore.words[i]));
      const bool byIndent = !byEmSpace && previousLineFirstIdx >= 0 &&
                            wordStore.words[i].x > wordStore.words[previousLineFirstIdx].x + indentThreshold &&
                            !endsWithHyphen(wordStore.words[i - 1]);
      if (byEmSpace || byIndent) {
        wordStore.words[i].paragraphStart = true;
      }
      previousLineFirstIdx = i;
    }

    const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
    if (tocIndex >= 0) {
      chapterTitle = epub->getTocItem(tocIndex).title;
    }
    bookTitle = epub->getTitle();
    author = epub->getAuthor();
  }

  if (wordStore.words.empty()) {
    LOG_ERR("CLIP", "No selectable words on current EPUB page");
    requestUpdate();
    return;
  }
  if (dictionaryRequest) {
    const auto hasRequestedWord = [&wordStore](const uint8_t pageOffset, const uint16_t wordOrdinal) {
      return std::any_of(wordStore.words.begin(), wordStore.words.end(),
                         [pageOffset, wordOrdinal](const WordRef& word) {
                           return word.pageIdx == pageOffset && word.pageWordIndex == wordOrdinal;
                         });
    };
    if (!hasRequestedWord(dictionaryRequest->firstPageOffset, dictionaryRequest->firstPageWordOrdinal) ||
        !hasRequestedWord(dictionaryRequest->lastPageOffset, dictionaryRequest->lastPageWordOrdinal)) {
      LOG_ERR("CLIP", "Dictionary clipping range exceeded selection storage (%u:%u..%u:%u)",
              static_cast<unsigned>(dictionaryRequest->firstPageOffset),
              static_cast<unsigned>(dictionaryRequest->firstPageWordOrdinal),
              static_cast<unsigned>(dictionaryRequest->lastPageOffset),
              static_cast<unsigned>(dictionaryRequest->lastPageWordOrdinal));
      Toast::show(renderer, tr(STR_CLIPPING_FAILED), ReaderUtils::readerForegroundBlack());
      requestUpdate();
      return;
    }
  }

  advanceCollector.reset();
  pauseReadingPaceTimer("clip_selection");
  auto clipSelection = makeUniqueNoThrow<ClipSelectionActivity>(
      renderer, mappedInput, std::move(wordStore), readerFontId, *section, startPage, layout.marginTop,
      layout.marginLeft, dictionaryRequest, ignoreInitialBackRelease);
  if (!clipSelection) {
    LOG_ERR("CLIP", "OOM: failed to allocate clip selection activity");
    resumeReadingPaceTimer("clip_selection_alloc_failed");
    requestUpdate();
    return;
  }
  startActivityForResult(std::move(clipSelection), [this, bookTitle = std::move(bookTitle), author = std::move(author),
                                                    chapterTitle = std::move(chapterTitle),
                                                    clippingLayoutSignature](const ActivityResult& result) {
    MemoryBudget::logHeapShape("clip.child_destroyed");
    const char* clippingFeedback = nullptr;
    bool saved = false;
    if (!result.isCancelled) {
      const auto& clip = std::get<ClippingResult>(result.data);
      if (clip.memoryError) {
        clippingFeedback = tr(STR_MEMORY_ERROR);
      } else if (!clip.text.empty()) {
        const size_t clippingIndex = CLIPPINGS.clippingCount();
        const auto addResult = CLIPPINGS.addClipping(
            static_cast<uint16_t>(currentSpineIndex), clip.sectionPage, clip.endSectionPage, clip.sectionPageCount,
            clip.startPageWordIndex, clip.endPageWordIndex, clip.wordCount, chapterTitle.c_str(), clip.paragraphIndex,
            clip.text, clip.tableSelection, clippingLayoutSignature, clip.sourceStart, clip.sourceEnd);
        bool exported = false;
        if (addResult == ClippingStore::AddResult::Added) {
          exported = ClippingsManager::saveClipping(bookTitle, author, chapterTitle,
                                                    static_cast<int>(clip.sectionPage) + 1, clip.text);
          if (!exported && !CLIPPINGS.removeClippingAt(clippingIndex)) {
            LOG_ERR("CLIP", "Failed to roll back clipping after export failure");
          }
        }
        saved = addResult == ClippingStore::AddResult::Added && exported;
        clippingFeedback = addResult == ClippingStore::AddResult::LimitReached ? tr(STR_CLIPPING_LIMIT_REACHED)
                           : saved                                             ? tr(STR_CLIPPING_SAVED)
                                                                               : tr(STR_CLIPPING_FAILED);
      }
    }
    resumeReadingPaceTimer("clip_selection_return");
    releaseReaderSdFontCachesForLowMemory(renderer, "CLIP", "clipping selection exit");
    MemoryBudget::logHeapShape("clip.after_font_release");
    pendingHeapShapeReaderRedrawStages.fetch_or(HEAP_SHAPE_REDRAW_CLIP, std::memory_order_relaxed);
    if (clippingFeedback) {
#if CROSSDINK_APP_CAP_TOUCH
      if (saved && mappedInput.hasTouchHardware() && requestUpdateAndWait() != RequestUpdateResult::Rendered) {
        LOG_ERR("CLIP", "Could not render saved highlight before clipping toast");
      }
#endif
      {
        RenderLock lock(*this);
        Toast::show(renderer, clippingFeedback, ReaderUtils::readerForegroundBlack());
      }
    }
    requestUpdate();
  });
}

void EpubReaderActivity::resetReadingPaceData() {
  stableReadingPace = {};
  lastBookTimeLeftSeconds = 0;
  pendingStableReadSeconds = 0;
#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 2
  const uint16_t oldAvg = stats.avgSecondsPerForwardPage;
  const uint16_t oldCount = stats.paceSampleCount;
#endif
  stats.setAverageForwardPageMillis(0);
  stats.paceSampleCount = 0;
  stats.estimatedTimeLeftSeconds = 0;
  sessionPaceSampleSeconds = 0;
  sessionPaceSampleCount = 0;
  sessionStartPaceMillis = 0;
  sessionStartPaceSampleCount = 0;
  armReadingPaceWarmup("reading_pace_reset");
  if (epub) {
    epub->setupCacheDir();
    ReaderExitSave::flushStats();  // held stats from the last close land first
    stats.save(epub->getCachePath());
  }
#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 2
  LOG_DBG("ERS", "Reading pace reset: avg=%u->%u samples=%u->%u totalReadingSeconds=%lu totalPagesTurned=%lu", oldAvg,
          stats.avgSecondsPerForwardPage, oldCount, stats.paceSampleCount,
          static_cast<unsigned long>(stats.totalReadingSeconds), static_cast<unsigned long>(stats.totalPagesTurned));
#endif
}

void EpubReaderActivity::resetCurrentBookStatsAfterDelete() {
  readingSessionJournal.flush();
  stats = BookReadingStats{};
  stableReadingPace = {};
  lastBookTimeLeftSeconds = 0;
  pendingStableReadSeconds = 0;
  sessionReadingSeconds = 0;
  dailyReadingSession.reset();
  sessionPaceSampleSeconds = 0;
  sessionPaceSampleCount = 0;
  sessionStartPaceMillis = 0;
  sessionStartPaceSampleCount = 0;
  pendingReadFolderMove = false;
  readingSessionDates.reset();
  armReadingPaceWarmup("book_stats_delete");
  initializeCompletionPromptTrigger();
}

void EpubReaderActivity::executeReaderQuickAction(CrossPointSettings::LONG_PRESS_MENU_ACTION action,
                                                  const bool dictionaryLookupFramebufferContainsPage,
                                                  const QuickLockTrigger quickLockTrigger) {
  clearPendingManualPageTurns(true, "quick-action");
  if (ReaderUtils::dispatchNavigationLongPressAction(action)) return;
  switch (action) {
    case CrossPointSettings::LONG_MENU_SLEEP:
      enterDeepSleep();
      break;
    case CrossPointSettings::LONG_MENU_CHANGE_FONT: {
      const uint8_t pointSize = closestBuiltinReaderPointSize(SETTINGS.readerFontPointSize);
      SETTINGS.fontFamily = (SETTINGS.fontFamily + 1) % CrossPointSettings::FONT_FAMILY_COUNT;
      SETTINGS.sdFontFamilyName[0] = '\0';
      SETTINGS.readerFontPointSize = pointSize;
      reindexCurrentSection();
      break;
    }
    case CrossPointSettings::LONG_MENU_TOGGLE_GUIDE_DOTS:
      SETTINGS.guideReadingEnabled = !SETTINGS.guideReadingEnabled;
      reindexCurrentSection();
      break;
    case CrossPointSettings::LONG_MENU_TOGGLE_FOCUS:
      SETTINGS.focusReadingEnabled = !SETTINGS.focusReadingEnabled;
      reindexCurrentSection();
      break;
    case CrossPointSettings::LONG_MENU_TOGGLE_BOOKMARK:
      onReaderMenuConfirm(EpubReaderMenuAction::BOOKMARK_TOGGLE);
      break;
    case CrossPointSettings::LONG_MENU_REFRESH_SCREEN:
      prepareManualRefresh();
      requestUpdate();
      break;
    case CrossPointSettings::LONG_MENU_SYNC_PROGRESS:
      onReaderMenuConfirm(EpubReaderMenuAction::SYNC);
      break;
    case CrossPointSettings::LONG_MENU_MARK_FINISHED: {
      const bool newCompleted = !stats.isCompleted;
      setBookCompleted(newCompleted);
      showCompletedFeedback(newCompleted);
    }
      requestUpdate();
      break;
    case CrossPointSettings::LONG_MENU_READING_STATS:
      onReaderMenuConfirm(EpubReaderMenuAction::READING_STATS);
      break;
    case CrossPointSettings::LONG_MENU_SCREENSHOT:
      onReaderMenuConfirm(EpubReaderMenuAction::SCREENSHOT);
      break;
    case CrossPointSettings::LONG_MENU_CYCLE_PAGE_TURN:
      openAutoPageTurnIntervalPicker(mappedInput.isPressed(MappedInputManager::Button::Confirm));
      break;
    case CrossPointSettings::LONG_MENU_FILE_TRANSFER:
      openFileTransfer();
      break;
    case CrossPointSettings::LONG_MENU_CALIBRE_WIRELESS:
      saveProgressBeforeRestart();
      activityManager.goToCalibreWireless(epub ? epub->getPath() : "");
      break;
    case CrossPointSettings::LONG_MENU_JOIN_NETWORK:
      saveProgressBeforeRestart();
      activityManager.goToJoinNetworkFileTransfer(epub ? epub->getPath() : "");
      break;
    case CrossPointSettings::LONG_MENU_CREATE_HOTSPOT:
      saveProgressBeforeRestart();
      activityManager.goToHotspotFileTransfer(epub ? epub->getPath() : "");
      break;
    case CrossPointSettings::LONG_MENU_TOGGLE_TILT_PAGE_TURN:
      if (halTiltSensor.isAvailable()) {
        SETTINGS.tiltPageTurn = SETTINGS.tiltPageTurn == CrossPointSettings::TILT_OFF ? CrossPointSettings::TILT_ON
                                                                                      : CrossPointSettings::TILT_OFF;
        saveGlobalSettingsPreservingBookOverrides();
        halTiltSensor.clearPendingEvents();
        showTiltPageTurnFeedback(SETTINGS.tiltPageTurn != CrossPointSettings::TILT_OFF);
        requestUpdate();
      }
      break;
    case CrossPointSettings::LONG_MENU_TOGGLE_DARK_MODE: {
      {
        RenderLock lock(*this);
        SETTINGS.screenInverted = !SETTINGS.screenInverted;
        saveGlobalSettingsPreservingBookOverrides();
      }
      requestUpdate();
      break;
    }
    case CrossPointSettings::LONG_MENU_FOOTNOTES:
      executeFootnoteQuickAction();
      break;
    case CrossPointSettings::LONG_MENU_FILE_BROWSER:
      activityManager.goToFileBrowser(epub ? epub->getPath() : "");
      break;
    case CrossPointSettings::LONG_MENU_ROTATE_FLIP:
      applyOrientation(ReaderUtils::flippedOrientation(SETTINGS.orientation));
      requestUpdate();
      break;
    case CrossPointSettings::LONG_MENU_TOGGLE_PAGE_TURN_GESTURES:
      handleGlobalPowerButtonAction(CrossPointSettings::TOGGLE_PAGE_TURN_GESTURES);
      break;
    case CrossPointSettings::LONG_MENU_SELECT_CHAPTER:
      if (epub) {
        mappedInput.suppressNextConfirmRelease();
        suppressPowerShortcutRelease();
        onReaderMenuConfirm(EpubReaderMenuAction::SELECT_CHAPTER);
      }
      break;
    case CrossPointSettings::LONG_MENU_LIBRARY:
      activityManager.goToLibrary();
      break;
    case CrossPointSettings::LONG_MENU_CREATE_CLIPPING:
      startClipSelection();
      break;
    case CrossPointSettings::LONG_MENU_LOOKUP_WORD:
      if (epub && Dictionary::exists(epub->getCachePath().c_str())) {
        openWordSelect(dictionaryLookupFramebufferContainsPage);
      } else {
        Toast::show(renderer, tr(STR_DICT_NO_DICT_SET), ReaderUtils::readerForegroundBlack());
        requestUpdate();
      }
      break;
    case CrossPointSettings::LONG_MENU_QUICK_ACTIONS:
      openQuickActionsPopup();
      break;
    case CrossPointSettings::LONG_MENU_QUICK_LOCK:
      handleGlobalPowerButtonAction(CrossPointSettings::SHORT_PWRBTN::QUICK_LOCK, quickLockTrigger);
      break;
    case CrossPointSettings::LONG_MENU_OFF:
    default:
      break;
  }
}

bool EpubReaderActivity::handleShortcutAction(const uint8_t rawAction) {
  const auto action = static_cast<CrossPointSettings::SHORT_PWRBTN>(rawAction);
  switch (action) {
    case CrossPointSettings::SHORT_PWRBTN::IGNORE:
      return true;
    case CrossPointSettings::SHORT_PWRBTN::PAGE_TURN:
      requestManualPageTurn(true, "home_button");
      return true;
    case CrossPointSettings::SHORT_PWRBTN::PREVIOUS_PAGE:
      requestManualPageTurn(false, "home_button");
      return true;
    case CrossPointSettings::SHORT_PWRBTN::NEARBY_POSITION_SYNC:
      onReaderMenuConfirm(EpubReaderMenuAction::NEARBY_POSITION_SYNC);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::ROTATE_FLIP:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_ROTATE_FLIP);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::SELECT_CHAPTER:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_SELECT_CHAPTER);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_FONT:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CHANGE_FONT);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_GUIDE_DOTS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_GUIDE_DOTS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_FOCUS_READING:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_FOCUS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_BOOKMARK:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_BOOKMARK);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::SYNC_PROGRESS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_SYNC_PROGRESS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::MARK_FINISHED:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_MARK_FINISHED);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::READING_STATS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_READING_STATS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::SCREENSHOT:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_SCREENSHOT);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CYCLE_PAGE_TURN:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CYCLE_PAGE_TURN);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::FILE_TRANSFER:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_FILE_TRANSFER);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CALIBRE_WIRELESS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CALIBRE_WIRELESS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::JOIN_NETWORK:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_JOIN_NETWORK);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CREATE_HOTSPOT:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CREATE_HOTSPOT);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_TILT_PAGE_TURN:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_TILT_PAGE_TURN);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_DARK_MODE:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_DARK_MODE);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::FOOTNOTES:
      executeFootnoteQuickAction();
      return true;
    case CrossPointSettings::SHORT_PWRBTN::FILE_BROWSER:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_FILE_BROWSER);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CREATE_CLIPPING:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CREATE_CLIPPING);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::LOOKUP_WORD:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_LOOKUP_WORD);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_HOME_BUTTON_IN_READER:
      toggleHomeButtonInReader();
      return true;
    case CrossPointSettings::SHORT_PWRBTN::QUICK_ACTIONS:
      openQuickActionsPopup();
      return true;
    case CrossPointSettings::SHORT_PWRBTN::BACK_HOME:
    case CrossPointSettings::SHORT_PWRBTN::HOME_READER:
      return dispatchShortcutAction(action);
    case CrossPointSettings::SHORT_PWRBTN::LIBRARY:
      return handleGlobalPowerButtonAction(action);
    case CrossPointSettings::SHORT_PWRBTN::QUICK_LOCK:
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_FRONTLIGHT:
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_PAGE_TURN_GESTURES:
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_TOUCHSCREEN:
      return handleGlobalPowerButtonAction(action);
    case CrossPointSettings::SHORT_PWRBTN::SLEEP:
    case CrossPointSettings::SHORT_PWRBTN::SLEEP_ONLY:
    case CrossPointSettings::SHORT_PWRBTN::WAKE_ONLY:
    case CrossPointSettings::SHORT_PWRBTN::FORCE_REFRESH:
    case CrossPointSettings::SHORT_PWRBTN::SHORT_PWRBTN_COUNT:
      return false;
  }
  return false;
}

bool EpubReaderActivity::handleShortcutAction(const CrossPointSettings::SHORT_PWRBTN action) {
  if (action == CrossPointSettings::SHORT_PWRBTN::HOME_READER || action == CrossPointSettings::SHORT_PWRBTN::BACK_HOME)
    return dispatchShortcutAction(action);
  switch (action) {
    case CrossPointSettings::SHORT_PWRBTN::PAGE_TURN:
      requestManualPageTurn(true, "shortcut");
      return true;
    case CrossPointSettings::SHORT_PWRBTN::PREVIOUS_PAGE:
      requestManualPageTurn(false, "shortcut");
      return true;
    case CrossPointSettings::SHORT_PWRBTN::NEARBY_POSITION_SYNC:
      onReaderMenuConfirm(EpubReaderMenuAction::NEARBY_POSITION_SYNC);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::ROTATE_FLIP:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_ROTATE_FLIP);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::SELECT_CHAPTER:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_SELECT_CHAPTER);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_FONT:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CHANGE_FONT);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_GUIDE_DOTS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_GUIDE_DOTS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_FOCUS_READING:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_FOCUS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_BOOKMARK:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_BOOKMARK);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::SYNC_PROGRESS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_SYNC_PROGRESS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::MARK_FINISHED:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_MARK_FINISHED);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::READING_STATS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_READING_STATS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::SCREENSHOT:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_SCREENSHOT);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CYCLE_PAGE_TURN:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CYCLE_PAGE_TURN);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::FILE_TRANSFER:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_FILE_TRANSFER);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_TILT_PAGE_TURN:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_TILT_PAGE_TURN);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_DARK_MODE:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_DARK_MODE);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::FILE_BROWSER:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_FILE_BROWSER);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CALIBRE_WIRELESS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CALIBRE_WIRELESS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::JOIN_NETWORK:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_JOIN_NETWORK);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CREATE_HOTSPOT:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CREATE_HOTSPOT);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CREATE_CLIPPING:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CREATE_CLIPPING);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::LOOKUP_WORD:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_LOOKUP_WORD);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::FOOTNOTES:
      executeFootnoteQuickAction();
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_HOME_BUTTON_IN_READER:
      toggleHomeButtonInReader();
      return true;
    case CrossPointSettings::SHORT_PWRBTN::QUICK_ACTIONS:
      openQuickActionsPopup();
      return true;
    case CrossPointSettings::SHORT_PWRBTN::LIBRARY:
      return handleGlobalPowerButtonAction(action);
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_FRONTLIGHT:
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_PAGE_TURN_GESTURES:
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_TOUCHSCREEN:
      return handleGlobalPowerButtonAction(action);
    default:
      return false;
  }
}

void EpubReaderActivity::openQuickActionsPopup() {
  clearPendingManualPageTurns(true, "quick-action");
  QuickActions::showConfiguredPopup(
      quickActionsPopup, [this] { requestUpdate(); },
      [this](const auto action) {
        mappedInput.setReaderTouchscreenOverride(false);
        if (action == CrossPointSettings::SHORT_PWRBTN::LOOKUP_WORD) {
          // The popup was the most recent render, so word selection must redraw
          // the reader page instead of reusing the popup framebuffer.
          executeReaderQuickAction(CrossPointSettings::LONG_MENU_LOOKUP_WORD,
                                   /*dictionaryLookupFramebufferContainsPage=*/false);
          return;
        }
        if (action == CrossPointSettings::SHORT_PWRBTN::SYNC_PROGRESS) {
          onReaderMenuConfirm(EpubReaderMenuAction::SYNC);
          return;
        }
        dispatchShortcutAction(action);
      },
      [this](const auto action) {
        return action != CrossPointSettings::SHORT_PWRBTN::READING_STATS || statsTrackingActive;
      });
  if (quickActionsPopup.isActive()) {
    mappedInput.setReaderTouchscreenOverride(true);
    quickActionsPopup.setCancelCallback([this] { mappedInput.setReaderTouchscreenOverride(false); });
  }
}

void EpubReaderActivity::openFootnoteSelect(const bool returnToReaderMenu) {
  if (currentPageFootnotes.empty()) return;
  if (currentPageFootnotes.size() == 1) {
    navigateToHref(currentPageFootnotes[0].href, true);
    requestUpdate();
    return;
  }

  std::unique_ptr<Page> page;
  FootnoteLinkTargets targets{};
  ReaderViewportLayout layout{};
  const int fontId = activeSectionFontId != 0 ? activeSectionFontId : SETTINGS.getReaderFontId();
  {
    RenderLock lock(*this);
    if (section) {
      page = section->loadPageFromSectionFile();
      if (page) {
        layout = computeReaderViewportLayout(renderer, automaticPageTurnActive);
        targets =
            buildFootnoteLinkTargets(*page, page->footnotes, renderer, fontId, layout.marginTop, layout.marginLeft);
      }
    }
  }

  pauseReadingPaceTimer("footnotes");
  const auto onResult = [this, returnToReaderMenu](const ActivityResult& result) {
    if (result.isCancelled) {
      if (returnToReaderMenu) {
        openReaderMenu();
      } else {
        resumeReadingPaceTimer("footnotes_cancel");
        requestUpdate();
      }
      return;
    }
    const auto* selected = std::get_if<FootnoteResult>(&result.data);
    if (selected) {
      navigateToHref(selected->href, true);
    } else {
      resumeReadingPaceTimer("footnotes_invalid_result");
    }
    requestUpdate();
  };

  bool allTargetsVisible =
      page && page->footnotes.size() == currentPageFootnotes.size() && page->footnotes.size() <= targets.size();
  if (allTargetsVisible) {
    for (size_t i = 0; i < page->footnotes.size(); ++i) {
      if (targets[i].width <= 0 || targets[i].height <= 0) {
        allTargetsVisible = false;
        break;
      }
    }
  }
  if (allTargetsVisible) {
    auto selector = makeUniqueNoThrow<EpubReaderFootnoteSelectActivity>(renderer, mappedInput, std::move(page), targets,
                                                                        fontId, layout.marginLeft, layout.marginTop);
    if (selector) {
      startActivityForResult(std::move(selector), onResult);
      return;
    }
    LOG_ERR("FNS", "OOM allocating footnote selector; falling back to list");
  }

  // Older or malformed page records can lack a drawable link ID. Keep every
  // destination reachable through the existing list in that case.
  auto list = makeUniqueNoThrow<EpubReaderFootnotesActivity>(renderer, mappedInput, currentPageFootnotes);
  if (list) {
    startActivityForResult(std::move(list), onResult);
  } else {
    LOG_ERR("FNS", "OOM allocating footnote fallback list");
    if (returnToReaderMenu) {
      openReaderMenu();
    } else {
      resumeReadingPaceTimer("footnotes_alloc_failed");
      requestUpdate();
    }
  }
}

void EpubReaderActivity::executeFootnoteQuickAction(const bool suppressInitialPowerRelease) {
  clearPendingManualPageTurns(true, "footnote");
  if (footnoteDepth > 0 && SETTINGS.pwrBtnFootnoteBack) {
    restoreSavedPosition();
    return;
  }
  if (currentPageFootnotes.size() > 1 && suppressInitialPowerRelease) suppressPowerShortcutRelease();
  openFootnoteSelect(false);
}

bool EpubReaderActivity::executeShortPowerButtonAction() {
  if (!mappedInput.wasReleased(MappedInputManager::Button::Power) ||
      mappedInput.getHeldTime() >= SETTINGS.getPowerButtonLongPressDuration()) {
    return false;
  }

  switch (SETTINGS.shortPwrBtn) {
    case CrossPointSettings::SHORT_PWRBTN::NEARBY_POSITION_SYNC:
      onReaderMenuConfirm(EpubReaderMenuAction::NEARBY_POSITION_SYNC);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::ROTATE_FLIP:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_ROTATE_FLIP);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::SELECT_CHAPTER:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_SELECT_CHAPTER);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_FONT:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CHANGE_FONT);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_GUIDE_DOTS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_GUIDE_DOTS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_FOCUS_READING:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_FOCUS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_BOOKMARK:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_BOOKMARK);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::SYNC_PROGRESS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_SYNC_PROGRESS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::MARK_FINISHED:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_MARK_FINISHED);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::READING_STATS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_READING_STATS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::SCREENSHOT:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_SCREENSHOT);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CYCLE_PAGE_TURN:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CYCLE_PAGE_TURN);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::FILE_TRANSFER:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_FILE_TRANSFER);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CALIBRE_WIRELESS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CALIBRE_WIRELESS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::JOIN_NETWORK:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_JOIN_NETWORK);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CREATE_HOTSPOT:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CREATE_HOTSPOT);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_TILT_PAGE_TURN:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_TILT_PAGE_TURN);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_DARK_MODE:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_DARK_MODE);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::FOOTNOTES:
      executeFootnoteQuickAction();
      return true;
    case CrossPointSettings::SHORT_PWRBTN::FILE_BROWSER:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_FILE_BROWSER);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CREATE_CLIPPING:
      mappedInput.suppressNextPowerConfirmRelease();
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CREATE_CLIPPING);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::LOOKUP_WORD:
      mappedInput.suppressNextPowerConfirmRelease();
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_LOOKUP_WORD);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_HOME_BUTTON_IN_READER:
      toggleHomeButtonInReader();
      return true;
    case CrossPointSettings::SHORT_PWRBTN::QUICK_ACTIONS:
      openQuickActionsPopup();
      return true;
    case CrossPointSettings::SHORT_PWRBTN::LIBRARY:
      return handleGlobalPowerButtonAction(static_cast<CrossPointSettings::SHORT_PWRBTN>(SETTINGS.shortPwrBtn));
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_FRONTLIGHT:
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_PAGE_TURN_GESTURES:
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_TOUCHSCREEN:
      // The global dispatcher pauses briefly after wake, so retain the reader
      // fallback for that first release and use the configured short action.
      return handleGlobalPowerButtonAction(static_cast<CrossPointSettings::SHORT_PWRBTN>(SETTINGS.shortPwrBtn));
    default:
      return false;
  }
}

bool EpubReaderActivity::consumeLongPowerButtonRelease() {
  if (!longPowerButtonHandled) {
    return false;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Power) ||
      !mappedInput.isPressed(MappedInputManager::Button::Power)) {
    longPowerButtonHandled = false;
    return true;
  }

  return false;
}

bool EpubReaderActivity::consumeLongPowerButtonHold() {
  if (longPowerButtonHandled || !mappedInput.isPressed(MappedInputManager::Button::Power) ||
      mappedInput.getHeldTime() < SETTINGS.getPowerButtonLongPressDuration()) {
    return false;
  }

  longPowerButtonHandled = true;
  return true;
}

bool EpubReaderActivity::executeLongPowerButtonAction() {
  if ((SETTINGS.longPwrBtn == CrossPointSettings::SHORT_PWRBTN::PAGE_TURN ||
       SETTINGS.longPwrBtn == CrossPointSettings::SHORT_PWRBTN::PREVIOUS_PAGE) ||
      !consumeLongPowerButtonHold()) {
    return false;
  }

  switch (SETTINGS.longPwrBtn) {
    case CrossPointSettings::SHORT_PWRBTN::ROTATE_FLIP:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_ROTATE_FLIP);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::SELECT_CHAPTER:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_SELECT_CHAPTER);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_FONT:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CHANGE_FONT);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_GUIDE_DOTS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_GUIDE_DOTS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_FOCUS_READING:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_FOCUS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_BOOKMARK:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_BOOKMARK);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::SYNC_PROGRESS:
      mappedInput.suppressNextPowerConfirmRelease();
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_SYNC_PROGRESS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::NEARBY_POSITION_SYNC:
      mappedInput.suppressNextPowerConfirmRelease();
      onReaderMenuConfirm(EpubReaderMenuAction::NEARBY_POSITION_SYNC);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::MARK_FINISHED:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_MARK_FINISHED);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::READING_STATS:
      mappedInput.suppressNextPowerConfirmRelease();
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_READING_STATS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::SCREENSHOT:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_SCREENSHOT);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CYCLE_PAGE_TURN:
      mappedInput.suppressNextPowerConfirmRelease();
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CYCLE_PAGE_TURN);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::FILE_TRANSFER:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_FILE_TRANSFER);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CALIBRE_WIRELESS:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CALIBRE_WIRELESS);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::JOIN_NETWORK:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_JOIN_NETWORK);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CREATE_HOTSPOT:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CREATE_HOTSPOT);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_TILT_PAGE_TURN:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_TILT_PAGE_TURN);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_DARK_MODE:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_TOGGLE_DARK_MODE);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::FOOTNOTES:
      executeFootnoteQuickAction(/*suppressInitialPowerRelease=*/true);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::FILE_BROWSER:
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_FILE_BROWSER);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::CREATE_CLIPPING:
      mappedInput.suppressNextPowerConfirmRelease();
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_CREATE_CLIPPING);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::LOOKUP_WORD:
      mappedInput.suppressNextPowerConfirmRelease();
      executeReaderQuickAction(CrossPointSettings::LONG_MENU_LOOKUP_WORD);
      return true;
    case CrossPointSettings::SHORT_PWRBTN::TOGGLE_HOME_BUTTON_IN_READER:
      toggleHomeButtonInReader();
      return true;
    case CrossPointSettings::SHORT_PWRBTN::QUICK_ACTIONS:
      openQuickActionsPopup();
      return true;
    case CrossPointSettings::SHORT_PWRBTN::LIBRARY:
      return handleGlobalPowerButtonAction(static_cast<CrossPointSettings::SHORT_PWRBTN>(SETTINGS.longPwrBtn));
    default:
      return false;
  }
}

void EpubReaderActivity::suppressPowerShortcutRelease() {
  mappedInput.suppressNextPowerRelease();
  mappedInput.suppressNextPowerConfirmRelease();
}

void EpubReaderActivity::setBookCompleted(bool isCompleted) {
  if (stats.isCompleted == isCompleted) {
    return;
  }

  stats.isCompleted = isCompleted;
  if (isCompleted && statsTrackingActive && !stats.finishedDateManual) {
    ReadingStatsDateTime now;
    if (getCurrentLocalReadingStatsDateTime(now)) {
      stats.finishedDate = now.date;
    }
  }
  if (isCompleted) {
    completionPromptShown = true;
    if (SETTINGS.removeReadBooksFromRecents) {
      RECENT_BOOKS.removeByPath(epub->getPath());
    }
    if (SETTINGS.moveFinishedToReadFolder && !isInReadFolder(epub->getPath())) {
      pendingReadFolderMove = true;
    }
  } else {
    if (SETTINGS.removeReadBooksFromRecents) {
      RECENT_BOOKS.addOrUpdateBook(epub->getPath(), epub->getTitle(), epub->getAuthor(), epub->getThumbBmpPath());
    }
    recentsEntryRemoved = false;
    pendingReadFolderMove = false;
  }
  refreshCachedTimeLeftEstimate();
  ReaderExitSave::flushStats();  // held stats from the last close land first
  if (!stats.save(epub->getCachePath())) return;
  SyncPending::mark(epub->getPath(), SyncPending::STATS_BIT);
  BookSyncFile::onFinishedChanged(epub->getPath(), isCompleted);
  if (statsTrackingActive) {
    if (isCompleted) {
      globalStats.completedBooks++;
    } else if (globalStats.completedBooks > 0) {
      globalStats.completedBooks--;
    }
    globalStats.save();
  }
}

void EpubReaderActivity::showCompletedFeedback(bool isCompleted) {
  completedFeedbackIsFinished = isCompleted;
  pendingCompletedFeedback = true;
  completedFeedbackShowTime = millis();
}

void EpubReaderActivity::showTiltPageTurnFeedback(bool enabled) {
  tiltPageTurnFeedbackEnabled = enabled;
  homeButtonInReaderFeedback = false;
  pendingTiltPageTurnFeedback = true;
  tiltPageTurnFeedbackShowTime = millis();
}

void EpubReaderActivity::toggleHomeButtonInReader() {
  if (!gpio.hasHomeKey()) return;
  SETTINGS.homeButtonInReaderEnabled = SETTINGS.homeButtonInReaderEnabled ? 0 : 1;
  if (!saveGlobalSettingsPreservingBookOverrides()) {
    LOG_ERR("ERS", "Failed to save Home button reader setting");
  }
  mappedInput.clearDeferredHomeGesture();
  tiltPageTurnFeedbackEnabled = SETTINGS.homeButtonInReaderEnabled;
  homeButtonInReaderFeedback = true;
  pendingTiltPageTurnFeedback = true;
  tiltPageTurnFeedbackShowTime = millis();
  requestUpdate();
}

void EpubReaderActivity::showRenderModeToast(const uint8_t renderMode) {
  if (normalizeRenderMode(renderMode) == EpubRenderMode::CrossDinkDefault) {
    return;
  }
  renderModeToastMode = normalizeRenderModeRaw(renderMode);
  pendingRenderModeToast = true;
  pendingSafeModeToast = false;
  renderModeToastShown = true;
  renderModeToastShowTime = millis();
}

void EpubReaderActivity::showSafeModeToast() {
  pendingSafeModeToast = true;
  pendingRenderModeToast = false;
  safeModeToastShown = true;
  renderModeToastShown = true;
  renderModeToastShowTime = millis();
}

bool EpubReaderActivity::storeRenderModeToastRegion(const char* msg) {
  renderModeToastRegionSaved = false;
  const Rect toast = Toast::bounds(renderer, msg);
  const size_t needed = renderer.getRegionByteSize(toast.x, toast.y, toast.width, toast.height);
  if (needed == 0) {
    return false;
  }
  if (!renderModeToastRegionBuffer || renderModeToastRegionBufferSize < needed) {
    renderModeToastRegionBuffer = makeUniqueNoThrow<uint8_t[]>(needed);
    if (!renderModeToastRegionBuffer) {
      renderModeToastRegionBufferSize = 0;
      LOG_ERR("ERS", "OOM: render-mode toast region backup (%u bytes)", static_cast<unsigned>(needed));
      return false;
    }
    renderModeToastRegionBufferSize = needed;
  }
  if (!renderer.copyRegionToBuffer(toast.x, toast.y, toast.width, toast.height, renderModeToastRegionBuffer.get(),
                                   renderModeToastRegionBufferSize)) {
    return false;
  }
  renderModeToastRegion = toast;
  renderModeToastRegionSaved = true;
  return true;
}

void EpubReaderActivity::drawRenderModeToastBuffer(const char* msg) {
  storeRenderModeToastRegion(msg);
  Toast::draw(renderer, msg, ReaderUtils::readerForegroundBlack());
}

bool EpubReaderActivity::restoreRenderModeToastRegion() {
  if (!renderModeToastRegionSaved || !renderModeToastRegionBuffer) {
    return false;
  }
  const bool restored = renderer.copyBufferToRegion(renderModeToastRegion.x, renderModeToastRegion.y,
                                                    renderModeToastRegion.width, renderModeToastRegion.height,
                                                    renderModeToastRegionBuffer.get(), renderModeToastRegionBufferSize);
  renderModeToastRegionSaved = false;
  renderModeToastRegionBuffer.reset();
  renderModeToastRegionBufferSize = 0;
  if (!restored) {
    return false;
  }
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  return true;
}

void EpubReaderActivity::applyOrientation(const uint8_t orientation) {
  const auto targetOrientation = ReaderUtils::toRendererOrientation(orientation);
  const bool settingsChanged = SETTINGS.orientation != orientation;
  const bool rendererChanged = renderer.getOrientation() != targetOrientation;

  // No-op only when both the persisted setting and the live renderer already match.
  if (!settingsChanged && !rendererChanged) {
    return;
  }

  clearPendingManualPageTurns(true, "rotation");

  {
    RenderLock lock(*this);

    // Preserve current reading position only when we need a live re-layout.
    if (rendererChanged && section) {
      prepareCurrentSectionForRelayout();
    }

    if (settingsChanged) {
      // Persist the selection for this book without changing global reader defaults.
      SETTINGS.orientation = orientation;
      saveCurrentBookReaderSettings();
    }

    if (rendererChanged) {
      // Update renderer orientation to match the new logical coordinate system.
      renderer.setOrientation(targetOrientation);

      // Reset section to force re-layout in the new orientation.
      section.reset();
    }
  }
}

uint16_t EpubReaderActivity::getAutoPageTurnIntervalSeconds() const {
  if (lastAutoPageTurnIntervalSeconds == 0) {
    return DEFAULT_AUTO_PAGE_TURN_INTERVAL_S;
  }
  return clampAutoPageTurnIntervalSeconds(lastAutoPageTurnIntervalSeconds);
}

void EpubReaderActivity::setAutoPageTurnIntervalSeconds(uint16_t seconds) {
  clearPendingManualPageTurns(true, "auto-turn");
  if (seconds == 0) {
    automaticPageTurnActive = false;
    return;
  }

  seconds = clampAutoPageTurnIntervalSeconds(seconds);
  lastAutoPageTurnIntervalSeconds = seconds;
  bookHasAutoPageTurnInterval = true;
  if (epub) {
    BookReaderSettingsData data = loadBookReaderSettingsFile(epub->getCachePath());
    data.hasAutoPageTurnInterval = true;
    data.autoPageTurnSeconds = seconds;
    if (saveBookReaderSettingsFile(epub->getCachePath(), data)) {
      initialBookReaderSettings.hasAutoPageTurnInterval = true;
      initialBookReaderSettings.autoPageTurnSeconds = seconds;
    }
  }
  lastPageTurnTime = millis();
  pageTurnDuration = static_cast<unsigned long>(seconds) * 1000UL;
  automaticPageTurnActive = true;

  // Reserve a text lane for the auto-turn label when the configured bottom bar has none.
  if (!ReaderUtils::bottomStatusBarHasTextLane()) {
    // Preserve current reading position so we can restore after reflow.
    RenderLock lock(*this);
    prepareCurrentSectionForRelayout();
    section.reset();
  }
}

bool EpubReaderActivity::handleEndOfBookPageTurn(const bool isForwardTurn) {
  if (!epub || currentSpineIndex <= 0 || currentSpineIndex < epub->getSpineItemsCount()) return false;

  RenderLock lock(*this);
  clearPendingManualPageTurns();
  // The suggestion menu owns navigation until it is dismissed.
  if (endOfBookOptions && endOfBookOptions->menuActive()) return true;

  if (isForwardTurn) {
    onGoHome();
  } else {
    currentSpineIndex = epub->getSpineItemsCount() - 1;
    nextPageNumber = 0;
    pendingPageJump = std::numeric_limits<uint16_t>::max();
    requestUpdate();
  }
  return true;
}

void EpubReaderActivity::requestManualPageTurn(const bool isForwardTurn, const char* source) {
  if (handleEndOfBookPageTurn(isForwardTurn)) return;
  finishManualPageTurnBrakeIfReady();
  const ManualPageTurnRequest request{isForwardTurn, source};
  if (pendingManualPageTurns.dispatchedDirectionOpposes(isForwardTurn)) {
    // The previous turn has already changed the page but is still rendering.
    // Queue the reversal so it executes once the render lock is released.
    pendingManualPageTurns.queueReversalOfDispatched(request);
    queuedTurnRendering.cancelDeferred();
    return;
  }
  const auto enqueueManualTurn = [this, request]() {
    if (pendingManualPageTurns.enqueue(request) == ManualPageTurnQueue::EnqueueResult::Cancelled) {
      // A reversal consumes the queued turn. Always redraw the page that is
      // still current: it may have been skipped or had its quality pass
      // cancelled before the reversal reached the input loop.
      queuedTurnRendering.cancelDeferred();
      requestUpdate();
    }
  };
  if (pendingManualPageTurns.hasPending()) {
    enqueueManualTurn();
    return;
  }

  if (RenderLock::peek() || (millis() - lastPageTurnTime) < MIN_MANUAL_PAGE_TURN_GAP_MS) {
    enqueueManualTurn();
    return;
  }

  pageTurn(isForwardTurn, source);
}

bool EpubReaderActivity::drainPendingManualPageTurn() {
  finishManualPageTurnBrakeIfReady();
  if (!pendingManualPageTurns.hasPending() || RenderLock::peek() ||
      (millis() - lastPageTurnTime) < MIN_MANUAL_PAGE_TURN_GAP_MS) {
    return false;
  }

  ManualPageTurnRequest request;
  if (!pendingManualPageTurns.takeNext(request)) return false;
  // This successor replaces the currently displayed page, so a prior deferred
  // quality pass no longer needs recovery.
  queuedTurnRendering.clear();
  pendingManualPageTurns.markDispatched(request);
  pageTurn(request.isForward, request.source);
  return true;
}

void EpubReaderActivity::cancelGrayscalePass(const char* reason) {
  aaCancelReason.store(reason, std::memory_order_relaxed);
  aaCancelEpoch.fetch_add(1, std::memory_order_acq_rel);
}

bool EpubReaderActivity::grayscalePassCancelled(const char* checkpoint) {
  const bool queuedTurn = pendingManualPageTurns.hasPending();
  if (!queuedTurn && aaCancelEpoch.load(std::memory_order_acquire) == aaRenderEpoch) return false;
  if (!aaCancelLogged) {
    aaCancelLogged = true;
    LOG_DBG("AA", "cancel reason=%s at=%s", queuedTurn ? "turn" : aaCancelReason.load(std::memory_order_relaxed),
            checkpoint);
  }
  // The page is left BW. A new render clears this; otherwise loop() redraws
  // the page with AA once the reader is foreground again (menu closed,
  // unlocked) or the queued turn was dropped (e.g. "prev" at the book start).
  aaRedrawPending.store(true, std::memory_order_release);
  return true;
}

void EpubReaderActivity::clearPendingManualPageTurns(const bool requestRecoveryRedraw, const char* aaReason) {
  cancelGrayscalePass(aaReason);
  pendingManualPageTurns.clear();
  if (queuedTurnRendering.cancelDeferred() && requestRecoveryRedraw) {
    requestUpdate();
  }
}

void EpubReaderActivity::finishManualPageTurnBrakeIfReady() {
  if (pendingManualPageTurns.hasDispatched() && !RenderLock::peek() &&
      (millis() - lastPageTurnTime) >= MIN_MANUAL_PAGE_TURN_GAP_MS) {
    pendingManualPageTurns.finishDispatched();
  }
}

bool EpubReaderActivity::isAtBookStart() const {
  return !activeFootnotePreview && section && currentSpineIndex == 0 && section->currentPage == 0;
}

void EpubReaderActivity::pageTurn(bool isForwardTurn, const char* source) {
  // Keep the chapter alive while the render task can replace it during loading.
  RenderLock lock(*this);
  if (!section) {
    clearPendingManualPageTurns(true, "no-section");
    requestUpdate();
    return;
  }
  if (!isForwardTurn && isAtBookStart()) {
    // First page of the book: nothing to go back to, so skip the redraw too.
    clearPendingManualPageTurns(true, "book-start");
    return;
  }
  pageLoadRetryCount = 0;
  lastTurnBackward = !isForwardTurn;
  turnFromSpine = currentSpineIndex;
  turnFromPage = section ? section->currentPage : -1;
  if (activeFootnotePreview) {
    if (isForwardTurn) {
      if (section && section->currentPage < section->pageCount - 1) {
        section->currentPage++;
      }
    } else {
      armReadingPaceWarmup("preview_back_page");
      if (section && section->currentPage > 0) {
        section->currentPage--;
      } else if (source && strcmp(source, "touch") == 0) {
        lock.unlock();
        restoreSavedPosition();
        return;
      }
    }
    lastPageTurnTime = millis();
    requestUpdate();
    return;
  }
  if (isForwardTurn) {
    refreshBookPageEstimate();
    const bool hadStablePosition =
        hasStableTextPosition && stableTextSpine == currentSpineIndex && stableTextPage == section->currentPage;
    const double stableStart = stableTextPosition;
    const bool paceWarmup = paceSampleWarmupPending;
    uint32_t forwardReadSeconds = 0;
    const bool shouldRecordForwardRead = forwardPageReadElapsed(forwardReadSeconds, source);
    recordCurrentPageReadingTime(source);
    const bool exitingChapter =
        section && !section->isBuilding() && section->pageCount > 0 && section->currentPage >= section->pageCount - 1;
    // Advance within the section while there are (or may still be) more pages: either a built
    // page ahead, or the section is still building (windowed), in which case more pages exist
    // beyond the current watermark and render()'s ensure-built pump will lay them out. Only when
    // the section is fully built AND we're on its last page do we move to the next spine -- using
    // the live pageCount alone would mistake the build watermark for the end of a giant spine.
    if (section->currentPage < section->pageCount - 1 || section->isBuilding() || section->isPartial()) {
      section->currentPage++;
    } else {
      if (shouldQueueCompletionPromptOnChapterExit()) {
        clearPendingManualPageTurns(true, "turn");
        completionPromptQueued = true;
        requestUpdate();
        return;
      }

      nextPageNumber = 0;
      currentSpineIndex++;
      section.reset();
    }
    pluginEvents.noteTurn(true);
    hasStableTextPosition = false;
    pendingStableReadSeconds = 0;
    if (hadStablePosition && shouldRecordForwardRead && !paceWarmup &&
        forwardReadSeconds >= MIN_READING_PACE_SAMPLE_SECONDS &&
        forwardReadSeconds <= SETTINGS.getReadingIdleTimeThresholdSeconds()) {
      pendingStableReadStart = stableStart;
      pendingStableReadSeconds = forwardReadSeconds;
      pendingStableReadSpine = currentSpineIndex;
      pendingStableReadPage = section ? section->currentPage : nextPageNumber;
    }
    if (shouldRecordForwardRead) {
      if (!exitingChapter) {
        recordForwardPagePaceSample(forwardReadSeconds, source);
      }
      if (statsTrackingActive) {
        stats.totalPagesTurned++;
        globalStats.totalPagesTurned++;
      }
    }
  } else {
    recordCurrentPageReadingTime(source);
    pluginEvents.noteTurn(false);
    hasStableTextPosition = false;
    pendingStableReadSeconds = 0;
    armReadingPaceWarmup("back_page");
    if (section->currentPage > 0) {
      section->currentPage--;
    } else if (currentSpineIndex > 0) {
      nextPageNumber = 0;
      pendingPageJump = std::numeric_limits<uint16_t>::max();
      currentSpineIndex--;
      section.reset();
    }
  }
  lastPageTurnTime = millis();
  requestUpdate();
}

// TODO: Failure handling
void EpubReaderActivity::render(RenderLock&& lock) {
  if (readerFontLoadPending) {
    readerFontLoadPending = false;
    ensureReaderSdFontLoaded(renderer, epub.get());
    workerLaneMissFontId = 0;
  }
#if CROSSDINK_SCALABLE_FONTS
  if (epub)
    bookFontSystem.ensure(*epub, renderer,
                          SETTINGS.publisherFontsEnabled(normalizeRenderMode(SETTINGS.epubRenderMode)));
#endif
  showOpeningFeedback();
  // The render task now owns the mutex requested by the input action. Background
  // indexing may resume only after this render releases it.
  backgroundBuildYieldForInput.store(false, std::memory_order_relaxed);
  // Cancel events from here on stop this render's AA pass.
  aaRenderEpoch = aaCancelEpoch.load(std::memory_order_acquire);
  aaCancelLogged = false;
  aaRedrawPending.store(false, std::memory_order_release);
  if (!epub) {
    return;
  }
  // A dictionary swap can restore fewer optional SD sizes under low memory.
  // Its new identity invalidates disk caches; reconcile the live section too.
  // A registered built-in safe-mode fallback remains usable.
  if (section && activeSectionFontId && !renderer.getFontMap().count(activeSectionFontId)) {
    LOG_INF("ERS", "Reader font set changed; rebuilding section at the current position");
    prepareCurrentSectionForRelayout();
    section.reset();
    activeSectionFontId = 0;
  }
  if (renderQuickActionsPopup()) {
    return;
  }

  const auto showPendingSyncSaveError = [this]() {
    if (!pendingSyncSaveError) return;
    pendingSyncSaveError = false;
    GUI.drawPopup(renderer, tr(STR_SAVE_PROGRESS_FAILED));
  };

  const auto queueLowMemoryLayoutAlert = [this](const bool goHomeOnBack) {
    snprintf(APP_STATE.pendingAlertTitle, sizeof(APP_STATE.pendingAlertTitle), "%s", tr(STR_EPUB_LAYOUT_MEMORY_TITLE));
    snprintf(APP_STATE.pendingAlertBody, sizeof(APP_STATE.pendingAlertBody), "%s", tr(STR_EPUB_LAYOUT_MEMORY_BODY));
    APP_STATE.pendingAlertGoHomeOnBack.store(goHomeOnBack, std::memory_order_relaxed);
    APP_STATE.hasPendingAlert.store(true, std::memory_order_release);
  };

  const auto showLowMemoryLayoutError = [this, &queueLowMemoryLayoutAlert]() {
    openingFeedback.finish();
    queueLowMemoryLayoutAlert(true);
    GUI.drawPopup(renderer, tr(STR_EPUB_LAYOUT_MEMORY_TITLE));
  };

  // A section build failure (e.g. an invalid/corrupt EPUB that fails XML parsing) leaves the
  // "Indexing" popup on screen with no way forward. Surface an explicit error instead of hanging.
  // clearScreen first so the error popup doesn't overlay the stale "Indexing" popup.
  const auto showBuildError = [this]() {
    openingFeedback.finish();
    renderer.clearScreen(ReaderUtils::readerBackgroundColor());
    GUI.drawPopup(renderer, tr(STR_INDEX_FAILED));
    pageBufferStale.store(false, std::memory_order_relaxed);
    automaticPageTurnActive = false;
  };

  const auto showPageLoadError = [this, &showPendingSyncSaveError]() {
    renderer.clearScreen(ReaderUtils::readerBackgroundColor());
    openingFeedback.finish();
    renderer.drawCenteredText(UI_12_FONT_ID, ReaderUtils::messageCenterY(renderer), tr(STR_PAGE_LOAD_ERROR),
                              ReaderUtils::readerForegroundBlack(), EpdFontFamily::BOLD);
    renderStatusBar();
    renderer.displayBuffer();
    pageBufferStale.store(false, std::memory_order_relaxed);
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
  };

  const auto showIndexingPopup = [this]() {
    // showIndexing's drawPopup() refreshes the panel itself; a second refresh of the same frame cost ~0.55-0.7 s.
    openingFeedback.showIndexing(renderer);
    // The popup is a Fast frame too: where Fast tracks the panel, the chapter's
    // first page needs no cleanup flash.
    if (!renderer.fastTracksPanel()) pagesUntilFullRefresh = 1;
  };

  bool buildCancelledForBack = false;
  const auto cancelBuildForBack = [this, &buildCancelledForBack]() {
    if (!sectionBuildCancelRequested.load(std::memory_order_relaxed)) {
      return false;
    }
    if (section && section->isBuilding()) {
      section->suspendBuild();
      if (section->isPartial()) sectionCacheRepair.markCommitted(currentSpineIndex);
    }
    buildCancelledForBack = true;
    automaticPageTurnActive = false;
    LOG_DBG("ERS", "EPUB section build cancelled by Back");
    return true;
  };

  // A freshly restarted reader has a less fragmented heap than one that has just
  // built and displayed several pages. Try that once before changing layout modes;
  // the RTC token marks the resumed attempt so it proceeds through the fallbacks.
  const auto restartForLowMemoryLayout = [this](const int targetPage, const int savedPage, const int pageCount,
                                                const char* stage) {
    if (lowMemoryPartialRestartAttempted || targetPage < 0 || targetPage >= std::numeric_limits<uint16_t>::max() ||
        currentSpineIndex < 0 || currentSpineIndex > std::numeric_limits<uint16_t>::max()) {
      return false;
    }
    LOG_ERR("ERS", "Low heap during %s; silent restarting to retry page %d (spine=%d)", stage, targetPage,
            currentSpineIndex);
    if (!saveProgress(currentSpineIndex, std::max(0, savedPage), std::max(0, pageCount))) {
      LOG_ERR("ERS", "Skipping silent restart because progress save failed");
      return false;
    }
    checkpointReadingStatsBeforeRestart();
    armSilentRestartReaderPageBuild(epub->getPath(), static_cast<uint16_t>(currentSpineIndex),
                                    static_cast<uint16_t>(targetPage), automaticPageTurnActive);
    lowMemoryPartialRestartAttempted = true;
    silentRestartToReader();
    return true;
  };

  // edge case handling for sub-zero spine index
  if (currentSpineIndex < 0) {
    currentSpineIndex = 0;
  }
  // based bounds of book, show end of book screen
  if (currentSpineIndex > epub->getSpineItemsCount()) {
    currentSpineIndex = epub->getSpineItemsCount();
  }
  sectionCacheRepair.resetForSpine(currentSpineIndex);
  if (sectionCacheRepair.hasFailed(currentSpineIndex)) {
    showPageLoadError();
    return;
  }

  // Show end of book screen
  if (currentSpineIndex == epub->getSpineItemsCount()) {
    if (!endOfBookOptions) {
      endOfBookOptions = makeUniqueNoThrow<EndOfBookOptions>(renderer);
      if (!endOfBookOptions) {
        LOG_ERR("ERS", "OOM: EndOfBookOptions (%u bytes)", static_cast<unsigned>(sizeof(EndOfBookOptions)));
      }
    }
    renderer.clearScreen();
    if (endOfBookOptions) {
      endOfBookOptions->loadOnce(epub->getPath());
      endOfBookMenuActive.store(endOfBookOptions->menuActive(), std::memory_order_relaxed);
      mappedInput.setMenuMode(endOfBookOptions->menuActive());
      endOfBookOptions->render(renderer, mappedInput);
    }
    openingFeedback.finish();
    renderer.displayBuffer();
    pageBufferStale.store(false, std::memory_order_relaxed);
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  const ReaderViewportLayout layout = computeReaderViewportLayout(
      renderer, automaticPageTurnActive, activeFootnotePreview || !pendingFootnotePreviewAnchor.empty());
  const uint16_t viewportWidth = layout.viewportWidth;
  const uint16_t viewportHeight = layout.viewportHeight;
  buildViewportWidth = viewportWidth;
  buildViewportHeight = viewportHeight;

  if (!section) {
    // Suspends a half-built next chapter so the load below resumes its partial cache.
    nextSection.reset();
    // A freshly loaded section can reuse the old one's address, and relayout-only
    // settings (spacing, alignment, hyphenation) are not in the prerender key, so
    // a frame drawn ahead for the previous section must never be taken.
    clearPrerenderedPage();
    // Section loading/indexing can need a large contiguous block. Return the
    // render-only strip before starting that work.
    releaseGrayscaleStripScratch();
    const uint32_t sectionStartMs = millis();
    const auto filepath = epub->getSpineItem(currentSpineIndex).href;
    LOG_DBG("ERS", "Loading file: %s, index: %d (free=%" PRIu32 ", maxAlloc=%" PRIu32 ")", filepath.c_str(),
            currentSpineIndex, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    const int readerFontId = SETTINGS.getReaderFontId();
    const EpubRenderMode selectedRenderMode = normalizeRenderMode(SETTINGS.epubRenderMode);
    EpubRenderMode usedRenderMode = selectedRenderMode;
    const bool buildingFootnotePreview = !pendingFootnotePreviewAnchor.empty();
    const bool forceCacheRepair = sectionCacheRepair.shouldBypassCache(currentSpineIndex);
    bool loadedSection = false;
    bool safeModeBuildSucceeded = false;
    partialRebuildStartFailed = false;
    partialRebuildAbortedForLowMemory = false;
    auto loadSectionWithFont = [&](const int fontId, const EpubRenderMode renderMode) {
      if (forceCacheRepair) {
        // The section header can be valid while a page payload is permanently
        // damaged. Skip it and rebuild from the retained XHTML source.
        LOG_INF("ERS", "Rebuilding damaged section cache from XHTML (spine=%d)", currentSpineIndex);
        activeSectionFontId = fontId;
        usedRenderMode = renderMode;
        return false;
      }
      const std::string cacheSuffix = buildingFootnotePreview
                                          ? footnotePreviewCacheSuffix(renderMode, pendingFootnotePreviewAnchor)
                                          : std::string(sectionCacheSuffixForRenderMode(renderMode));
      section = makeUniqueNoThrow<Section>(epub, currentSpineIndex, renderer, cacheSuffix.c_str());
      if (!section) {
        LOG_ERR("ERS", "Failed to allocate section for spine %d (font=%d, free=%" PRIu32 ", maxAlloc=%" PRIu32 ")",
                currentSpineIndex, fontId, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
        return false;
      }
      const ReaderRenderSpec spec =
          readerRenderSpecForProfile(fontId, viewportWidth, viewportHeight, buildProfileForRenderMode(renderMode));
      if (!section->loadSectionFile(spec)) {
        section.reset();
        return false;
      }
      activeSectionFontId = fontId;
      usedRenderMode = renderMode;
      return true;
    };

    loadedSection = loadSectionWithFont(readerFontId, selectedRenderMode);
    showOpeningFeedback();
    if (loadedSection && pendingReferenceUnitOffset) {
      // A finalized cache knows where rendered pages start, but it does not retain
      // the source-unit mapping needed to resolve an exact stable-page target.
      // Rebuild this section with the reference target attached instead of treating
      // the source fraction as a rendered-page fraction.
      LOG_DBG("ERS", "Rebuilding cached section %d to resolve stable-page target", currentSpineIndex);
      section.reset();
      loadedSection = false;
    }
    if (loadedSection && !pendingRelayoutReposition) {
      cachedChapterTotalPageCount = 0;
    }
    const bool partialCacheLoaded = loadedSection && section && section->isPartial();
    // A partial that already holds the reading position is drawn as is; the loop's
    // deferred extension build resumes it after the page is on the panel.
    // Paragraph and page-ratio relayouts are not partial-safe, so only a text offset counts.
    const int partialTarget = pendingPageJump.has_value() ? *pendingPageJump : std::max(0, nextPageNumber);
    const bool partialCoversTarget =
        partialCacheLoaded && !buildingFootnotePreview && !pendingPercentJump && pendingAnchor.empty() &&
        pendingClippingIndex == UINT16_MAX && pendingParagraphIndex == UINT16_MAX &&
        (pendingRelayoutReposition
             ? cachedVisibleTextOffset && section->getPageForVisibleTextOffset(*cachedVisibleTextOffset).has_value()
             : partialTarget < static_cast<int>(section->pageCount));

    if (!loadedSection || (partialCacheLoaded && !partialCoversTarget)) {
      if (!loadedSection) {
        // Font selection previews can leave glyph and advance-table caches resident.
        // Drop them before allocating a replacement layout after a render-spec mismatch.
        releaseReaderSdFontCachesForLowMemory(renderer, "ERS", "uncached section build");
      }
      if (partialCacheLoaded) {
        LOG_DBG("ERS", "Partial cache found (%u pages), resuming build... (free=%" PRIu32 ", maxAlloc=%" PRIu32 ")",
                section->pageCount, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
      } else {
        LOG_DBG("ERS", "Cache not found, building... (free=%" PRIu32 ", maxAlloc=%" PRIu32 ")", ESP.getFreeHeap(),
                ESP.getMaxAllocHeap());
      }

      const auto popupFn = [this]() {
        if (renderer.hasFrameBuffer()) {
          openingFeedback.showIndexing(renderer);
        }
      };

      bool layoutAbortedForLowMemory = false;
      bool fallbackBuildSucceeded = false;
      bool usedReadablePartialFallback = false;
      EpubRenderMode lastAttemptedRenderMode = selectedRenderMode;
      bool lastAttemptUsedSafeMode = false;
      auto buildSectionWithProfile = [&](const int fontId, const SectionBuildProfile& profile) {
        lastAttemptedRenderMode = profile.renderMode;
        lastAttemptUsedSafeMode = profile.safeMode;
        const std::string cacheSuffix =
            buildingFootnotePreview ? footnotePreviewCacheSuffix(profile.renderMode, pendingFootnotePreviewAnchor)
                                    : std::string(sectionCacheSuffixForRenderMode(profile.renderMode));
        const bool reuseLoadedPartial =
            section && section->isPartial() && fontId == activeSectionFontId && profile.renderMode == usedRenderMode;
        if (!reuseLoadedPartial) {
          section.reset();
          section = makeUniqueNoThrow<Section>(epub, currentSpineIndex, renderer, cacheSuffix.c_str());
          if (!section) {
            LOG_ERR("ERS",
                    "Failed to allocate %s section builder for spine %d (free=%" PRIu32 ", maxAlloc=%" PRIu32 ")",
                    profile.label, currentSpineIndex, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
            layoutAbortedForLowMemory = true;
            return false;
          }
        }

        bool attemptLayoutAbortedForLowMemory = false;
        uint16_t resolvedReferencePage = 0;
        SectionBuildOptions buildOptions{
            buildingFootnotePreview ? pendingFootnotePreviewAnchor.c_str() : nullptr,
            static_cast<uint16_t>(buildingFootnotePreview ? FOOTNOTE_PREVIEW_MAX_PAGES : 0)};
        if (pendingReferenceUnitOffset) {
          buildOptions.referenceUnitOffset = *pendingReferenceUnitOffset;
          buildOptions.referenceUnitCount = pendingReferenceUnitCount;
          buildOptions.referenceUnitsAreCharacters = pendingReferenceUnitsAreCharacters;
          buildOptions.resolvedReferencePage = &resolvedReferencePage;
        }
        const ReaderRenderSpec spec = readerRenderSpecForProfile(fontId, viewportWidth, viewportHeight, profile);
        const bool needsFullBuild = buildingFootnotePreview || pendingPercentJump ||
                                    pendingClippingIndex != UINT16_MAX || pendingParagraphIndex != UINT16_MAX;
        bool buildSucceeded = false;
        if (needsFullBuild) {
          showIndexingPopup();
          {
            GfxRenderer::FrameBufferLoan loan(renderer);
            buildSucceeded =
                section->createSectionFile(spec, popupFn, nullptr, &attemptLayoutAbortedForLowMemory, buildOptions);
            if (buildSucceeded && pendingReferenceUnitOffset) {
              pendingResolvedReferencePage = resolvedReferencePage;
            }
          }
        } else {
          const int target = pendingPageJump.has_value() ? *pendingPageJump : (nextPageNumber < 0 ? 0 : nextPageNumber);
          const size_t spineBytes =
              epub->getCumulativeSpineItemSize(currentSpineIndex) -
              (currentSpineIndex > 0 ? epub->getCumulativeSpineItemSize(currentSpineIndex - 1) : 0);
          const bool willInflate = !section->hasHtmlCache();
          const bool anchorJump = !pendingAnchor.empty();
          const auto anchorPageReady = [&]() {
            const auto page = section->findAnchor(pendingAnchor);
            return page.has_value() &&
                   (static_cast<int>(*page) < static_cast<int>(section->pageCount) || section->isBuildComplete());
          };
          bool showPopup = false;
          if (anchorJump) {
            showPopup = !anchorPageReady() && spineBytes > BUILD_POPUP_BYTE_THRESHOLD;
          } else {
            const bool targetAvailable = target < static_cast<int>(section->pageCount);
            // Paging back lands on the "last page" sentinel; its depth is unknown until the
            // build ends, so judge by chapter size and let popupDeadlineMs catch slow builds.
            const bool lastPageJump = target == std::numeric_limits<uint16_t>::max();
            showPopup = !targetAvailable && (lastPageJump ? spineBytes > BUILD_POPUP_BYTE_THRESHOLD
                                                          : ((spineBytes > BUILD_POPUP_BYTE_THRESHOLD && willInflate) ||
                                                             target > BUILD_POPUP_PAGE_THRESHOLD));
          }
          if (showPopup) {
            showIndexingPopup();
          }
          buildPopupPending = !showPopup;
          // Opening at a page: show it before the font prewarm (backgroundBuildTick runs it).
          // Anchor and last-page jumps build most of the chapter up front, so keep it there.
          // Nearby relayout landings can use on-demand font widths for the first page;
          // deep restores still benefit from an eager scan before reflowing the prefix.
          const bool nearbyTarget = !pendingRelayoutReposition || cachedChapterPageNumber <= BUILD_POPUP_PAGE_THRESHOLD;
          buildOptions.deferAdvancePrewarm = !anchorJump && nearbyTarget &&
                                             target != std::numeric_limits<uint16_t>::max() &&
                                             !buildOptions.isPreview();
          const unsigned long buildStartMs = millis();
          bool started;
          {
            GfxRenderer::FrameBufferLoan loan(renderer);
            started = section->startBuild(spec, buildOptions, [this] { showBuildPopup(); });
          }
          if (started) {
            bool buildFailed = false;
            while (!section->isBuildComplete() &&
                   (anchorJump                  ? !anchorPageReady()
                    : pendingRelayoutReposition ? !isRelayoutCatchUpComplete()
                                                : static_cast<int>(section->pageCount) <= target)) {
              if (cancelBuildForBack()) {
                break;
              }
              if (buildPopupPending && millis() - buildStartMs >= BUILD_POPUP_DEADLINE_MS) {
                showBuildPopup();
              }
              if (!section->buildSomeMore(INTERACTIVE_BUILD_PAGES_PER_CHUNK)) {
                LOG_ERR("ERS", "Failed during incremental section build");
                buildFailed = true;
                break;
              }
            }
            if (!buildFailed && pendingRelayoutReposition && section->isBuilding() && isRelayoutCatchUpComplete()) {
              LOG_DBG("ERS", "Incremental relayout reached reading position: pages=%u target=%d", section->pageCount,
                      cachedChapterPageNumber);
            }
            attemptLayoutAbortedForLowMemory =
                attemptLayoutAbortedForLowMemory || section->lastBuildLayoutAbortedForLowMemory();
            const bool requestedPageAvailable = anchorJump ? anchorPageReady()
                                                : pendingRelayoutReposition
                                                    ? isRelayoutCatchUpComplete()
                                                    : target >= 0 && target < static_cast<int>(section->pageCount);
            if (buildCancelledForBack) {
              buildFailed = false;
            }
            if (buildFailed && attemptLayoutAbortedForLowMemory && requestedPageAvailable) {
              LOG_ERR("ERS", "Incremental section build paused for low heap after reaching requested page");
              attemptLayoutAbortedForLowMemory = false;
              buildFailed = false;
            }
            buildSucceeded =
                buildCancelledForBack || (!buildFailed && (section->pageCount > 0 || section->isBuildComplete()));
          } else {
            attemptLayoutAbortedForLowMemory =
                attemptLayoutAbortedForLowMemory || section->lastBuildLayoutAbortedForLowMemory();
          }
          buildPopupPending = false;
        }
        layoutAbortedForLowMemory = attemptLayoutAbortedForLowMemory;
        if (buildSucceeded) {
          activeSectionFontId = fontId;
          usedRenderMode = profile.renderMode;
          safeModeBuildSucceeded = profile.safeMode;
          LOG_DBG(
              "ERS",
              "%s section cache built: spine=%d font=%d mode=%u embedded=%u focus=%u guide=%u pages=%u free=%" PRIu32
              " "
              "maxAlloc=%" PRIu32 " building=%u",
              profile.label, currentSpineIndex, fontId, static_cast<unsigned>(profile.renderMode),
              static_cast<unsigned>(profile.embeddedStyle), static_cast<unsigned>(profile.focusReadingEnabled),
              static_cast<unsigned>(profile.guideReadingEnabled), section->pageCount, ESP.getFreeHeap(),
              ESP.getMaxAllocHeap(), section->isBuilding() ? 1U : 0U);
        }
        return buildSucceeded;
      };

      auto buildWithFallback = [&](const SectionBuildProfile& profile) {
        layoutAbortedForLowMemory = false;
        const bool succeeded = buildSectionWithProfile(readerFontId, profile);
        return SectionBuildAttempt{succeeded, layoutAbortedForLowMemory};
      };
      auto beforeFallbackRetry = [&](const SectionBuildProfile& profile) {
        if (profile.safeMode) {
          LOG_ERR("ERS", "EPUB section layout aborted for low heap; retrying Safe Mode");
          releaseReaderSdFontCachesForLowMemory(renderer, "ERS", "safe mode section rebuild");
          return;
        }
        LOG_ERR("ERS", "EPUB section layout aborted for low heap; retrying mode %u",
                static_cast<unsigned>(profile.renderMode));
        releaseReaderSdFontCachesForLowMemory(renderer, "ERS", "fallback section rebuild");
      };
      const SectionBuildAttempt initialAttempt = buildWithFallback(buildProfileForRenderMode(selectedRenderMode));
      const bool canRestartInitialLayout = !buildingFootnotePreview && !pendingPercentJump && pendingAnchor.empty() &&
                                           pendingClippingIndex == UINT16_MAX && pendingParagraphIndex == UINT16_MAX;
      if (!initialAttempt.succeeded && initialAttempt.lowMemory && canRestartInitialLayout) {
        const int target = pendingPageJump.has_value() ? *pendingPageJump : std::max(0, nextPageNumber);
        const int savedPage =
            section && section->pageCount > 0 ? std::min(target, static_cast<int>(section->pageCount) - 1) : target;
        const int estimatedPages = section ? section->estimatedTotalPages() : 0;
        if (restartForLowMemoryLayout(target, savedPage, estimatedPages, "initial EPUB layout")) {
          return;
        }
      }
      const SectionFallbackResult fallbackResult = runSectionBuildFallbacks(
          selectedRenderMode, shouldAttemptSafeModeFallback(), buildWithFallback, beforeFallbackRetry, &initialAttempt);
      fallbackBuildSucceeded = fallbackResult.succeeded;
      layoutAbortedForLowMemory = fallbackResult.lastAttemptLowMemory;

      if (buildCancelledForBack) {
        return;
      }

      if (!fallbackBuildSucceeded && layoutAbortedForLowMemory && section && section->isPartial() &&
          section->pageCount > 0 && !buildingFootnotePreview && !pendingPercentJump && pendingAnchor.empty() &&
          pendingClippingIndex == UINT16_MAX && pendingParagraphIndex == UINT16_MAX && !pendingRelayoutReposition) {
        LOG_ERR("ERS", "Incremental build stopped for low heap; retaining readable partial cache (%u pages)",
                section->pageCount);
        fallbackBuildSucceeded = true;
        usedReadablePartialFallback = true;
        partialRebuildAbortedForLowMemory = true;
        activeSectionFontId = readerFontId;
        usedRenderMode = lastAttemptedRenderMode;
        safeModeBuildSucceeded = lastAttemptUsedSafeMode;
        queueLowMemoryLayoutAlert(false);
      }

      if (!fallbackBuildSucceeded) {
        if (forceCacheRepair) sectionCacheRepair.markFailed(currentSpineIndex);
        if (layoutAbortedForLowMemory) {
          LOG_ERR("ERS", "EPUB section layout aborted for low heap; chapter exceeds safe layout memory");
        }
        if (!layoutAbortedForLowMemory) {
          LOG_ERR("ERS", "Failed to persist page data to SD");
        }
        const bool shouldRestoreFootnoteOrigin = buildingFootnotePreview && footnoteDepth > 0;
        section.reset();
        if (buildingFootnotePreview) {
          pendingFootnotePreviewAnchor.clear();
          activeFootnotePreview = false;
        }
        if (shouldRestoreFootnoteOrigin) {
          footnoteDepth--;
          const SavedPosition& origin = savedPositions[footnoteDepth];
          LOG_ERR("ERS", "Footnote preview build failed; restoring origin spine %d page %d", origin.spineIndex,
                  origin.pageNumber);
          pendingAnchor.clear();
          pendingPageJump.reset();
          currentSpineIndex = origin.spineIndex;
          nextPageNumber = origin.pageNumber;
          armReadingPaceWarmup("footnote_preview_failed_restore");
          requestUpdate();
          return;
        }
        if (layoutAbortedForLowMemory) {
          showLowMemoryLayoutError();
        } else {
          showBuildError();
        }
        return;
      }
      if (!section->isBuilding()) {
        releaseReaderSdFontCachesForLowMemory(renderer, "ERS", "section cache build");
      }
      if (usedReadablePartialFallback) {
        LOG_DBG("ERS",
                "Continuing from readable partial cache after failed build: pages=%u free=%" PRIu32
                " maxAlloc=%" PRIu32,
                section->pageCount, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
      } else {
        LOG_DBG("ERS", "Cache build complete: pages=%u font=%d mode=%u free=%" PRIu32 " maxAlloc=%" PRIu32,
                section->pageCount, activeSectionFontId, static_cast<unsigned>(usedRenderMode), ESP.getFreeHeap(),
                ESP.getMaxAllocHeap());
      }

      if (!buildingFootnotePreview && safeModeBuildSucceeded) {
        applySafeModeReaderSettings();
        initialBookReaderSettings.hasSafeModeOverride = true;
        bookHasRenderModeOverride = true;
        if (!saveSafeModeReaderSettingsForCache(epub->getCachePath())) {
          LOG_ERR("ERS", "Failed to save Safe Mode reader settings");
        }
        captureReaderSettings(initialBookReaderSettings.readerSettings);
      }

    } else {
      LOG_DBG("ERS",
              "Cache found, skipping build... (pages=%u partial=%u, font=%d mode=%u free=%" PRIu32 ", maxAlloc=%" PRIu32
              ")",
              section->pageCount, partialCacheLoaded ? 1U : 0U, activeSectionFontId,
              static_cast<unsigned>(usedRenderMode), ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    }

    activeFootnotePreview = buildingFootnotePreview;

    if (!buildingFootnotePreview && usedRenderMode != selectedRenderMode && !safeModeBuildSucceeded) {
      SETTINGS.epubRenderMode = static_cast<uint8_t>(usedRenderMode);
      bookHasRenderModeOverride = true;
      saveBookRenderModeForCache(epub->getCachePath(), SETTINGS.epubRenderMode);
    }
    const bool renderModeChangedDuringLoad = usedRenderMode != selectedRenderMode;
    if (!buildingFootnotePreview && safeModeBuildSucceeded && !safeModeToastShown) {
      showSafeModeToast();
    } else if (!buildingFootnotePreview && renderModeChangedDuringLoad &&
               usedRenderMode != EpubRenderMode::CrossDinkDefault && !renderModeToastShown) {
      showRenderModeToast(static_cast<uint8_t>(usedRenderMode));
    }

    PerfLog::bookOpenStage("section", millis() - sectionStartMs);
    if (!section) {
      LOG_ERR("ERS", "Section load/build did not produce a section");
      PerfLog::bookOpenEnd();
      showPendingSyncSaveError();
      return;
    }

    if (pendingPageJump.has_value()) {
      section->currentPage = *pendingPageJump;
      if (pendingClippingIndex != UINT16_MAX && pendingClippingIndex < CLIPPINGS.clippingCount()) {
        const Clipping* clipping = CLIPPINGS.clippingAt(pendingClippingIndex);
        const uint16_t fallbackPage = static_cast<uint16_t>(std::max(0, section->currentPage));
        std::string clippingText;
        clippingText.reserve(CLIPPING_TEXT_MAX);
        if (clipping) CLIPPINGS.readClippingText(*clipping, clippingText);
        section->currentPage =
            clipping ? resolveClippingJumpPage(*section, *clipping, clippingText, fallbackPage) : fallbackPage;
        LOG_DBG("ERS", "Resolved clipping %u to page %d", pendingClippingIndex, section->currentPage);
      } else if (pendingParagraphIndex != UINT16_MAX) {
        const uint16_t fallbackPage = static_cast<uint16_t>(std::max(0, section->currentPage));
        section->currentPage = resolveParagraphJumpPage(*section, pendingParagraphIndex, fallbackPage);
        LOG_DBG("ERS", "Resolved paragraph %u to page %d", pendingParagraphIndex, section->currentPage);
      }
      pendingClippingIndex = UINT16_MAX;
      pendingParagraphIndex = UINT16_MAX;
      pendingPageJump.reset();
    } else {
      section->currentPage = nextPageNumber;
      if (section->currentPage < 0) {
        section->currentPage = 0;
      }
    }

    if (!pendingAnchor.empty()) {
      // Resolve from the pages laid out so far and/or the on-disk map (finalized or partial).
      const auto page = section->findAnchor(pendingAnchor);
      if (page && static_cast<int>(*page) < static_cast<int>(section->pageCount)) {
        section->currentPage = *page;
        LOG_DBG("ERS", "Resolved anchor '%s' to page %d", pendingAnchor.c_str(), *page);
      } else if (page) {
        LOG_DBG("ERS", "Anchor '%s' resolved to unavailable page %d in section %d (pages=%u)", pendingAnchor.c_str(),
                *page, currentSpineIndex, section->pageCount);
      } else {
        LOG_DBG("ERS", "Anchor '%s' not found in section %d", pendingAnchor.c_str(), currentSpineIndex);
      }
      pendingAnchor.clear();
      pendingFootnotePreviewAnchor.clear();
    }

    if (pendingPercentJump && section->pageCount > 0) {
      // Apply the pending percent jump now that we know the new section's page count.
      int newPage = pendingResolvedReferencePage
                        ? static_cast<int>(*pendingResolvedReferencePage)
                        : static_cast<int>(pendingSpineProgress * static_cast<float>(section->pageCount));
      if (newPage >= section->pageCount) {
        newPage = section->pageCount - 1;
      }
      section->currentPage = newPage;
      if (pendingClippingIndex != UINT16_MAX && pendingClippingIndex < CLIPPINGS.clippingCount()) {
        const Clipping* clipping = CLIPPINGS.clippingAt(pendingClippingIndex);
        const uint16_t fallbackPage = static_cast<uint16_t>(std::max(0, section->currentPage));
        std::string clippingText;
        clippingText.reserve(CLIPPING_TEXT_MAX);
        if (clipping) CLIPPINGS.readClippingText(*clipping, clippingText);
        section->currentPage =
            clipping ? resolveClippingJumpPage(*section, *clipping, clippingText, fallbackPage) : fallbackPage;
        LOG_DBG("ERS", "Resolved clipping %u to page %d", pendingClippingIndex, section->currentPage);
      } else if (pendingParagraphIndex != UINT16_MAX) {
        const uint16_t fallbackPage = static_cast<uint16_t>(std::max(0, section->currentPage));
        section->currentPage = resolveParagraphJumpPage(*section, pendingParagraphIndex, fallbackPage);
        LOG_DBG("ERS", "Resolved paragraph %u to page %d", pendingParagraphIndex, section->currentPage);
      }
      pendingClippingIndex = UINT16_MAX;
      pendingParagraphIndex = UINT16_MAX;
      pendingPercentJump = false;
      pendingReferenceUnitOffset.reset();
      pendingReferenceUnitCount = 0;
      pendingReferenceUnitsAreCharacters = false;
      pendingResolvedReferencePage.reset();
    }

    // Keep negative page numbers in bounds now. Upper-bound clamping waits until after
    // lazy build catch-up because pageCount may still be only a partial-build watermark.
    if (section->currentPage < 0) {
      section->currentPage = 0;
    }
  }

  // Extend the build to the requested page if needed. This covers a partial cache that is
  // already loaded but not actively building; pages already available do no work here.
  const int requestedPageBeforeCatchUp = section->currentPage;
  if (!activeFootnotePreview && partialRebuildAbortedForLowMemory && section->pageCount > 0 &&
      section->currentPage >= static_cast<int>(section->pageCount)) {
    const bool shouldSilentRestartForPartialLowMemory =
        !lowMemoryPartialRestartAttempted && section->lastBuildLayoutAbortedForLowMemory() &&
        section->currentPage == static_cast<int>(section->pageCount) &&
        section->pageCount < std::numeric_limits<uint16_t>::max() && currentSpineIndex >= 0 &&
        currentSpineIndex <= std::numeric_limits<uint16_t>::max();
    if (shouldSilentRestartForPartialLowMemory) {
      const uint16_t lastReadablePage = section->pageCount - 1;
      const uint16_t targetPage = section->pageCount;
      const int estimatedPages = section->estimatedTotalPages();
      if (restartForLowMemoryLayout(targetPage, lastReadablePage, estimatedPages, "partial EPUB layout")) {
        return;
      }
    }
    LOG_ERR("ERS", "Requested page %d exceeds low-memory partial watermark %u; showing last readable page",
            section->currentPage, section->pageCount);
    section->currentPage = section->pageCount - 1;
  }
  if (!activeFootnotePreview && section->isPartial() && section->currentPage >= static_cast<int>(section->pageCount)) {
    showIndexingPopup();
  }
  const bool needsBlockingCatchUp = section->currentPage >= static_cast<int>(section->pageCount) &&
                                    ((!activeFootnotePreview && section->isPartial()) || section->isBuilding());
  bool catchUpCancelled = false;
  bool catchUpFailed = false;
  const auto runBlockingCatchUp = [&]() {
    while (!activeFootnotePreview && section->isPartial() &&
           section->currentPage >= static_cast<int>(section->pageCount)) {
      if (!section->isBuilding()) {
        const int renderFontId = activeSectionFontId != 0 ? activeSectionFontId : SETTINGS.getReaderFontId();
        const SectionBuildProfile profile = buildProfileForRenderMode(normalizeRenderMode(SETTINGS.epubRenderMode));
        if (!section->startBuild(readerRenderSpecForProfile(renderFontId, viewportWidth, viewportHeight, profile))) {
          LOG_ERR("ERS", "Failed to start partial extension build");
          catchUpFailed = true;
          return;
        }
      }
      while (!section->isBuildComplete() && section->currentPage >= static_cast<int>(section->pageCount)) {
        if (cancelBuildForBack()) {
          catchUpCancelled = true;
          return;
        }
        if (!section->buildSomeMore(INTERACTIVE_BUILD_PAGES_PER_CHUNK)) {
          LOG_ERR("ERS", "Failed during incremental section build");
          catchUpFailed = true;
          return;
        }
      }
    }

    if (section->isBuilding()) {
      while (!section->isBuildComplete() && section->currentPage >= static_cast<int>(section->pageCount)) {
        if (cancelBuildForBack()) {
          catchUpCancelled = true;
          return;
        }
        if (!section->buildSomeMore(INTERACTIVE_BUILD_PAGES_PER_CHUNK)) {
          LOG_ERR("ERS", "Failed during incremental section build");
          catchUpFailed = true;
          return;
        }
      }
    }
  };

  if (needsBlockingCatchUp) {
    // The panel keeps its current image, and the page below is redrawn from
    // scratch. Let miniz use the framebuffer while this catch-up blocks.
    releaseGrayscaleStripScratch();
    GfxRenderer::FrameBufferLoan loan(renderer);
    runBlockingCatchUp();
  }
  if (catchUpCancelled) {
    return;
  }
  if (catchUpFailed) {
    if (section->lastBuildLayoutAbortedForLowMemory() && section->pageCount > 0) {
      partialRebuildAbortedForLowMemory = true;
      const int partialWatermark = static_cast<int>(section->pageCount);
      if (requestedPageBeforeCatchUp == partialWatermark &&
          restartForLowMemoryLayout(partialWatermark, partialWatermark - 1, section->estimatedTotalPages(),
                                    "partial EPUB catch-up")) {
        return;
      }
      section->currentPage = std::min(section->currentPage, static_cast<int>(section->pageCount) - 1);
      LOG_ERR("ERS", "Blocking build stopped for low heap; retaining %u readable partial pages", section->pageCount);
      queueLowMemoryLayoutAlert(false);
    } else {
      sectionCacheRepair.markFailed(currentSpineIndex);
      section.reset();
      showBuildError();
      return;
    }
  }

  // The requested page is now as built as it will get. Clamp any past-the-end target
  // against the final count, including the UINT16_MAX "last page" sentinel.
  if (!section->isBuilding() && section->pageCount > 0 &&
      section->currentPage >= static_cast<int>(section->pageCount)) {
    section->currentPage = section->pageCount - 1;
  }

  applyDeferredReposition();

  if (!activeFootnotePreview) {
    refreshStableTextProgress();
    refreshBookPageEstimate();
    refreshChapterGroupEstimate(viewportWidth, viewportHeight);
  }

  // A queued successor makes this page transient. Leave the existing
  // framebuffer untouched and let the next queued turn render the final page.
  // This check must precede clearScreen so the differential baseline remains
  // the page currently held by the panel.
  if (pendingManualPageTurns.hasPending()) {
    queuedTurnRendering.markDeferred();
    pageShownAtMs = 0UL;
    return;
  }

  showOpeningFeedback();
  renderer.clearScreen(ReaderUtils::readerBackgroundColor());

  if (section->pageCount == 0) {
    LOG_DBG("ERS", "No pages to render");
    openingFeedback.finish();
    renderer.drawCenteredText(UI_12_FONT_ID, ReaderUtils::messageCenterY(renderer), tr(STR_EMPTY_CHAPTER),
                              ReaderUtils::readerForegroundBlack(), EpdFontFamily::BOLD);
    renderStatusBar();
    renderer.displayBuffer();
    pageBufferStale.store(false, std::memory_order_relaxed);
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  if (section->currentPage < 0 || section->currentPage >= section->pageCount) {
    LOG_DBG("ERS", "Page out of bounds: %d (max %d)", section->currentPage, section->pageCount);
    openingFeedback.finish();
    renderer.drawCenteredText(UI_12_FONT_ID, ReaderUtils::messageCenterY(renderer), tr(STR_OUT_OF_BOUNDS),
                              ReaderUtils::readerForegroundBlack(), EpdFontFamily::BOLD);
    renderStatusBar();
    renderer.displayBuffer();
    pageBufferStale.store(false, std::memory_order_relaxed);
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  {
    // Unified page read: the in-progress build's in-RAM table if it has reached the page,
    // otherwise the on-disk file (finalized section, or a partial from a previous session).
    const int turnFontId = activeSectionFontId != 0 ? activeSectionFontId : SETTINGS.getReaderFontId();
    auto p = takePrerenderedPage(prerenderLayoutKey(renderer, layout, turnFontId));
    const bool prerendered = p != nullptr;
    if (!p) p = section->loadPage(section->currentPage);
    if (!p) {
      if (sectionCacheRepair.isStaging(currentSpineIndex)) {
        LOG_ERR("ERS", "Page read still failed after rebuilding section cache (spine=%d, page=%d)", currentSpineIndex,
                section->currentPage);
        sectionCacheRepair.markFailed(currentSpineIndex);
        pageLoadRetryCount = 0;
        showPageLoadError();
        return;
      }
      pageLoadRetryCount++;
      if (pageLoadRetryCount <= MAX_PAGE_LOAD_RETRIES) {
        LOG_ERR("ERS", "Failed to load page from SD (retry %d); keeping committed section cache", pageLoadRetryCount);
        nextPageNumber = section->currentPage;
        section->abandonBuild();
        section.reset();
        requestUpdate();
        automaticPageTurnActive = false;
        showPendingSyncSaveError();
        return;
      }

      LOG_ERR("ERS", "Page read failed after %d retries; rebuilding from XHTML", pageLoadRetryCount);
      sectionCacheRepair.begin(currentSpineIndex);
      pageLoadRetryCount = 0;
      nextPageNumber = section->currentPage;
      section->abandonBuild();
      section.reset();
      requestUpdate();
      automaticPageTurnActive = false;
      showPendingSyncSaveError();
      return;
    }
    pageLoadRetryCount = 0;
    if (sectionCacheRepair.isStaging(currentSpineIndex) && !section->isBuilding()) {
      sectionCacheRepair.markCommitted(currentSpineIndex);
    }
    if (showOpeningFeedback()) renderer.clearScreen(ReaderUtils::readerBackgroundColor());

    // Preview pages are transient note windows, not full chapter pages with reusable footnote metadata.
    if (activeFootnotePreview) {
      currentPageFootnotes.clear();
    } else {
      currentPageFootnotes = std::move(p->footnotes);
    }

    const int renderFontId = activeSectionFontId != 0 ? activeSectionFontId : SETTINGS.getReaderFontId();
    const uint32_t pageStartMs = millis();
    const bool pageShown = renderContents(std::move(p), renderFontId, layout.marginTop, layout.marginRight,
                                          layout.marginBottom, layout.marginLeft, /*updatePanel=*/true, prerendered);
    PerfLog::bookOpenStage("page", millis() - pageStartMs);
    PerfLog::bookOpenEnd();
    if (!pageShown) {
      currentPageFootnotes.clear();
#if CROSSDINK_APP_CAP_TOUCH
      currentPageFootnoteTouchTargets.fill({});
#endif
      renderer.clearScreen(ReaderUtils::readerBackgroundColor());
      openingFeedback.finish();
      GUI.drawPopup(renderer, renderer.isSdCardFont(renderFontId) ? tr(STR_MEMORY_ERROR) : tr(STR_PAGE_LOAD_ERROR));
      pageBufferStale.store(false, std::memory_order_relaxed);
      automaticPageTurnActive = false;
      showPendingSyncSaveError();
      return;
    }
    pageBufferStale.store(false, std::memory_order_relaxed);
    lastRenderCompleteMs = millis();
    const uint8_t heapShapeRedrawStages = pendingHeapShapeReaderRedrawStages.exchange(0, std::memory_order_relaxed);
    if (heapShapeRedrawStages & HEAP_SHAPE_REDRAW_CLIP) {
      MemoryBudget::logHeapShape("clip.reader_redrawn");
    }
    if (heapShapeRedrawStages & HEAP_SHAPE_REDRAW_DICT) {
      MemoryBudget::logHeapShape("dict.reader_redrawn");
    }
    if (!activeFootnotePreview) pluginEvents.rendered(static_cast<int>(getCurrentBookProgressPercent() * 100));
    pageShownAtMs = activeFootnotePreview ? 0UL : millis();
    startDailyReadingInterval();
  }
  if (!activeFootnotePreview) {
    const int totalPages = section->estimatedTotalPages();
    // render() also runs on menu/bookmark/screenshot re-renders. Avoid repeating
    // the same progress.bin write unless the rendered position or estimated total changed.
    if (progressSaveRequiredAfterRelayout || currentSpineIndex != lastSavedSpineIndex ||
        section->currentPage != lastSavedPage || totalPages != lastSavedPageCount) {
      if (!queueProgressSave(currentSpineIndex, section->currentPage, totalPages, progressSaveRequiredAfterRelayout)) {
        pendingSyncSaveError = true;
      } else if (progressSaveRequiredAfterRelayout) {
        progressSaveRequiredAfterRelayout = false;
      }
    }
    // No-op when the B/W send already kicked it for this page.
    kickDrawAhead();
    queueCompletionPromptIfNeeded();
  }

  showPendingSyncSaveError();
  if (renderQuickActionsPopup()) return;

  if (pendingScreenshot) {
    pendingScreenshot = false;
    ScreenshotUtil::takeScreenshot(renderer);
  }
}

bool EpubReaderActivity::restoreCurrentPageBufferAfterSilentIndex() {
  if (!section || section->pageCount == 0 || section->currentPage < 0 ||
      section->currentPage >= static_cast<int>(section->pageCount)) {
    LOG_ERR("ERS", "Cannot restore reader frame after silent indexing: invalid current page");
    return false;
  }

  auto page = section->loadPage(section->currentPage);
  if (!page) {
    LOG_ERR("ERS", "Failed to load current page for silent-index framebuffer restore");
    return false;
  }

  const ReaderViewportLayout layout = computeReaderViewportLayout(renderer, automaticPageTurnActive);
  renderer.clearScreen(ReaderUtils::readerBackgroundColor());
  const int renderFontId = activeSectionFontId != 0 ? activeSectionFontId : SETTINGS.getReaderFontId();
  return renderContents(std::move(page), renderFontId, layout.marginTop, layout.marginRight, layout.marginBottom,
                        layout.marginLeft, /*updatePanel=*/false);
}

void EpubReaderActivity::maybeStartHomeThumbWorker() {
#if defined(portNUM_PROCESSORS) && portNUM_PROCESSORS > 1
  if (homeThumbWorker.attempted || !homeThumbWorker.done || !epub) return;
  // Written by the render task; zero while an overlay is up. A stale read only
  // moves the start by one loop.
  const unsigned long shownAt = pageShownAtMs;
  if (shownAt == 0 || millis() - shownAt < HOME_THUMB_IDLE_MS) return;
  homeThumbWorker.attempted = true;
  if (!epub->hasCoverImage()) return;

  const auto specs =
      HomeCoverThumbs::forActiveTheme(epub->getPath(), UITheme::getInstance().getMetrics().homeCoverHeight);
  const std::string coverBmpPath = epub->getThumbBmpPath();
  homeThumbWorker.specs = {};
  for (uint8_t i = 0; i < specs.count; ++i) {
    const std::string thumbPath = HomeCoverThumbs::path(epub->getPath(), coverBmpPath, specs.items[i]);
    if (thumbPath.empty() || !Storage.exists(thumbPath.c_str())) {
      homeThumbWorker.specs.items[homeThumbWorker.specs.count++] = specs.items[i];
    }
  }
  if (homeThumbWorker.specs.count == 0) return;
  // The decoder and inflate buffers and the stack go to PSRAM (SD only, no flash).
  constexpr uint32_t STACK_BYTES = 8192;
  if (!MemoryBudget::hasHeap(MemoryBudget::snapshot(), 48U * 1024U, 4096U)) {
    LOG_DBG("ERS", "Skipping Home thumbs: low heap (free=%" PRIu32 ", maxAlloc=%" PRIu32 ")", ESP.getFreeHeap(),
            ESP.getMaxAllocHeap());
    return;
  }
  powerManager.beginBackgroundWork();
  // Idle priority: page draw-ahead and next-chapter indexing preempt it.
  if (!startPsramWorker(homeThumbWorkerMain, "HomeThumbs", STACK_BYTES, this, &homeThumbWorker.task, TaskCores::kWorker,
                        tskIDLE_PRIORITY)) {
    homeThumbWorker.task = nullptr;
    powerManager.endBackgroundWork();
    LOG_ERR("ERS", "Cannot start Home thumb worker");
  }
#endif
}

void EpubReaderActivity::homeThumbWorkerMain(void* param) {
  auto* self = static_cast<EpubReaderActivity*>(param);
  const unsigned long start = millis();
  bool made = true;
  for (uint8_t i = 0; i < self->homeThumbWorker.specs.count; ++i) {
    made = HomeCoverThumbs::generate(*self->epub, self->homeThumbWorker.specs.items[i]) && made;
  }
  LOG_DBG("ERS", "Home thumbs %s: %u in %lums on core %d, stack left %u", made ? "made" : "failed",
          static_cast<unsigned>(self->homeThumbWorker.specs.count), millis() - start, xPortGetCoreID(),
          static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
  powerManager.endBackgroundWork();
  PerfLog::noteTaskExit("HomeThumbs");
  // The activity may be destroyed as soon as this is given.
  xSemaphoreGive(self->homeThumbWorker.done);
  parkPsramWorker();
}

void EpubReaderActivity::waitHomeThumbWorker() {
  if (!homeThumbWorker.task) return;
  xSemaphoreTake(homeThumbWorker.done, portMAX_DELAY);
  deletePsramWorker(homeThumbWorker.task);
  homeThumbWorker.task = nullptr;
}

// Render task or idle loop, RenderLock held.
bool EpubReaderActivity::startImageCacheWorker(const Page& page, const int marginLeft, const int marginTop,
                                               const int spine, const int pageIndex) {
#if defined(portNUM_PROCESSORS) && portNUM_PROCESSORS > 1
  auto& job = imageCacheWorker;
  if (!job.done || !section || !psramHeapAvailable() || !renderer.hasFrameBuffer()) return false;
  const ImageBlock* first = nullptr;
  for (const auto& element : page.elements) {
    if (element->getTag() != TAG_PageImage) continue;
    const auto& block = static_cast<const PageImage&>(*element).getImageBlock();
    if (block.needsDecode()) {
      first = &block;
      break;
    }
  }
  if (!first) return false;
  if (job.task) {
    // Same page drawn again (overlay closed, repeat render): still loading.
    if (!joinImageCacheWorker(/*cancel=*/false) && job.count > 0 &&
        job.items[0].block->getImagePath() == first->getImagePath()) {
      job.spine = spine;
      job.pageIndex = pageIndex;
      return true;
    }
    joinImageCacheWorker(/*cancel=*/true);
  }

  // Caches are only written for images that fit the screen; anything else, or
  // more images than the job holds, keeps the inline path.
  const int screenWidth = renderer.getScreenWidth();
  const int screenHeight = renderer.getScreenHeight();
  uint8_t count = 0;
  bool fits = true;
  for (const auto& element : page.elements) {
    if (element->getTag() != TAG_PageImage) continue;
    const auto& block = static_cast<const PageImage&>(*element).getImageBlock();
    if (!block.needsDecode()) continue;
    const int x = element->xPos + marginLeft;
    const int y = element->yPos + marginTop;
    if (count == ImageCacheWorker::MAX_IMAGES || x < 0 || y < 0 || x + block.getWidth() > screenWidth ||
        y + block.getHeight() > screenHeight) {
      fits = false;
      break;
    }
    auto& item = job.items[count];
    item.x = static_cast<int16_t>(x);
    item.y = static_cast<int16_t>(y);
    item.result = ImageBlock::CacheBuild::Cancelled;
    // Two short path strings per image, freed when the job is joined.
    item.block = makeUniqueNoThrow<ImageBlock>(block);
    if (!item.block) {
      fits = false;
      break;
    }
    ++count;
  }

  // PSRAM, once per reader session: the decoder draws into this frame while
  // it streams the pixel cache; the panel's frame stays with the render task.
  if (fits && !job.frame) job.frame = makePsramByteBufferNoThrow(renderer.getBufferSize());
  if (fits && job.frame && !job.renderer) job.renderer = renderer.makeOffscreen(job.frame.get());
  // Decoder buffers and the stack go to PSRAM (SD only, no flash).
  constexpr uint32_t STACK_BYTES = 12288;
  if (fits && (!job.renderer || !MemoryBudget::hasHeap(MemoryBudget::snapshot(), 48U * 1024U, 4096U))) {
    LOG_ERR("ERS", "Image cache worker unavailable (frame=%u, free=%" PRIu32 ", maxAlloc=%" PRIu32 ")",
            job.frame ? 1U : 0U, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    fits = false;
  }
  if (!fits || count == 0) {
    for (uint8_t i = 0; i < count; ++i) job.items[i].block.reset();
    return false;
  }
  job.renderer->syncOffscreenFrom(renderer, job.frame.get());
  job.renderer->setRenderMode(GfxRenderer::BW);
  for (uint8_t i = 0; i < count; ++i) job.items[i].block->beginBackgroundCache();
  job.count = count;
  job.spine = spine;
  job.pageIndex = pageIndex;
  job.cancel.store(false);
  job.redraw.store(false);
  powerManager.beginBackgroundWork();
  // Priority 1 on the worker core: the loop task (2) preempts it for input.
  if (!startPsramWorker(imageCacheWorkerMain, "ImageCache", STACK_BYTES, this, &job.task, TaskCores::kWorker)) {
    job.task = nullptr;
    powerManager.endBackgroundWork();
    for (uint8_t i = 0; i < count; ++i) job.items[i].block.reset();
    job.count = 0;
    LOG_ERR("ERS", "Cannot start image cache worker");
    return false;
  }
  LOG_DBG("ERS", "Image caches building in background: %u image(s), first %s", static_cast<unsigned>(count),
          job.items[0].block->getImagePath().c_str());
  return true;
#else
  (void)page;
  (void)marginLeft;
  (void)marginTop;
  return false;
#endif
}

void EpubReaderActivity::imageCacheWorkerMain(void* param) {
  auto* self = static_cast<EpubReaderActivity*>(param);
  auto& job = self->imageCacheWorker;
  const unsigned long start = millis();
  const auto extract = [](void* context, const char* source, const char* destination) {
    auto* reader = static_cast<EpubReaderActivity*>(context);
    return reader->epub->extractItemToFile(source, destination, 4096, &reader->imageCacheWorker.cancel);
  };
  const auto seed = [](void* context, const char* source, const int width, const int height, const char* destination) {
    return static_cast<EpubReaderActivity*>(context)->epub->seedOptimizerImageCache(source, width, height, destination);
  };
  const auto load = [](void* context, const char* source, size_t& size) {
    auto* reader = static_cast<EpubReaderActivity*>(context);
    return reader->epub->readItemToPsram(source, size, &reader->imageCacheWorker.cancel);
  };
  for (uint8_t i = 0; i < job.count && !job.cancel.load(); ++i) {
    auto& item = job.items[i];
    item.result =
        item.block->buildCacheInBackground(*job.renderer, item.x, item.y, self, extract, seed, load, job.cancel);
  }
  const bool cancelled = job.cancel.load();
  LOG_DBG("ERS", "Image caches %s: %u in %lums, stack left %u", cancelled ? "cancelled" : "done",
          static_cast<unsigned>(job.count), millis() - start,
          static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
  // Built or failed, the page draws differently now.
  if (!cancelled) job.redraw.store(true);
  powerManager.endBackgroundWork();
  // The activity may be destroyed as soon as this is given.
  xSemaphoreGive(job.done);
  parkPsramWorker();
}

bool EpubReaderActivity::joinImageCacheWorker(const bool cancel) {
  auto& job = imageCacheWorker;
  if (!job.task) return true;
  if (cancel) job.cancel.store(true);
  // A cancelled job stops within one ZIP chunk or decoded block.
  if (xSemaphoreTake(job.done, cancel ? portMAX_DELAY : 0) != pdTRUE) return false;
  deletePsramWorker(job.task);
  job.task = nullptr;
  // The render that joins draws the result; no second redraw.
  job.redraw.store(false);
  for (uint8_t i = 0; i < job.count; ++i) {
    if (job.items[i].result == ImageBlock::CacheBuild::Failed) job.items[i].block->rememberFailure();
    job.items[i].block.reset();
  }
  job.count = 0;
  return true;
}

bool EpubReaderActivity::isRelayoutCatchUpComplete() const {
  if (!pendingRelayoutReposition) return true;
  return section && isRelayoutCatchUpComplete(*section);
}

bool EpubReaderActivity::isRelayoutCatchUpComplete(const Section& candidate) const {
  if (!pendingRelayoutReposition) return true;

  bool positionResolved = static_cast<int>(candidate.pageCount) > cachedChapterPageNumber;
  if (cachedVisibleTextOffset) {
    positionResolved = candidate.getPageForVisibleTextOffset(*cachedVisibleTextOffset).has_value();
  } else if (cachedPageParagraphIndex != UINT16_MAX) {
    positionResolved = candidate.isBuilding()
                           ? candidate.findParagraphDuringBuild(cachedPageParagraphIndex).has_value()
                           : candidate.getPageForParagraphIndex(cachedPageParagraphIndex).has_value();
  }
  // A previous finalized cache may cover the entire chapter. Wait only until
  // the current reading position is available; incremental indexing then keeps
  // its usual small look-ahead window instead of rebuilding the old page count.
  return positionResolved;
}

bool EpubReaderActivity::applyDeferredReposition() {
  if ((!cachedVisibleTextOffset && cachedChapterTotalPageCount == 0) || !section) {
    return false;
  }

  if (section->isBuilding() && !isRelayoutCatchUpComplete()) {
    return false;
  }

  const bool completedRelayout = pendingRelayoutReposition;
  bool changed = false;
  if (currentSpineIndex == cachedSpineIndex) {
    bool restoredFromContent = false;
    if (cachedVisibleTextOffset) {
      if (const auto contentPage = section->getPageForVisibleTextOffset(*cachedVisibleTextOffset, true)) {
        section->currentPage = *contentPage;
        restoredFromContent = true;
        changed = true;
        LOG_DBG("ERS", "Resolved visible text offset %lu to page %d",
                static_cast<unsigned long>(*cachedVisibleTextOffset), section->currentPage);
      }
    }

    bool restoredFromParagraph = false;
    if (!restoredFromContent && cachedPageParagraphIndex != UINT16_MAX) {
      if (const auto paragraphPage = section->getPageForParagraphIndex(cachedPageParagraphIndex)) {
        uint16_t newStartPage = *paragraphPage;
        if (newStartPage >= section->pageCount) {
          newStartPage = section->pageCount > 0 ? section->pageCount - 1 : 0;
        }

        uint16_t newEndPage = newStartPage + 1;
        while (newEndPage < section->pageCount) {
          const auto pIdx = section->getParagraphIndexForPage(newEndPage);
          if (!pIdx || *pIdx != cachedPageParagraphIndex) {
            break;
          }
          newEndPage++;
        }

        const uint16_t newSpan = std::max<uint16_t>(1, newEndPage - newStartPage);
        const uint16_t oldSpan = std::max<uint16_t>(1, cachedPageParagraphSpan);
        const uint16_t oldOffset = std::min<uint16_t>(cachedPageParagraphOffset, oldSpan - 1);
        uint16_t newOffset = 0;
        if (oldSpan > 1 && newSpan > 1) {
          newOffset = static_cast<uint16_t>((static_cast<uint32_t>(oldOffset) * (newSpan - 1) + (oldSpan - 1) / 2) /
                                            (oldSpan - 1));
        }

        section->currentPage = newStartPage + newOffset;
        restoredFromParagraph = true;
        changed = true;
        LOG_DBG("ERS", "Resolved cached paragraph %u offset %u/%u to page %d (span %u)", cachedPageParagraphIndex,
                oldOffset, oldSpan, section->currentPage, newSpan);
      }
    }

    // A zero page count carries no ratio to scale, so proportional repositioning is
    // skipped rather than dividing by it.
    if (!restoredFromContent && !restoredFromParagraph && !section->isBuilding() && cachedChapterTotalPageCount > 0 &&
        section->pageCount != cachedChapterTotalPageCount) {
      const float progress =
          static_cast<float>(cachedChapterPageNumber) / static_cast<float>(cachedChapterTotalPageCount);
      int newPage = static_cast<int>(progress * static_cast<float>(section->pageCount));
      if (newPage < 0) newPage = 0;
      if (section->pageCount > 0 && newPage >= static_cast<int>(section->pageCount)) {
        newPage = section->pageCount - 1;
      }
      if (newPage != section->currentPage) {
        section->currentPage = newPage;
        changed = true;
      }
    }
  }

  cachedTocIndex = -1;
  cachedChapterPageNumber = 0;
  cachedChapterTotalPageCount = 0;
  cachedVisibleTextOffset.reset();
  pendingRelayoutReposition = false;
  cachedPageParagraphIndex = UINT16_MAX;
  cachedPageParagraphOffset = 0;
  cachedPageParagraphSpan = 0;
  if (completedRelayout) {
    progressSaveRequiredAfterRelayout = true;
  }
  return changed;
}

bool EpubReaderActivity::saveProgress(int spineIndex, int currentPage, int pageCount,
                                      const bool allowDuringFootnotePreview, const bool hold) {
  if (activeFootnotePreview && !allowDuringFootnotePreview) {
    return true;
  }
  if (!epub) {
    return false;
  }
  std::optional<uint32_t> visibleTextOffset;
  // A preview section's page table describes the note, not the chapter being saved, so
  // its offsets must never be attached to the reading-origin save.
  if (!activeFootnotePreview && section && spineIndex == currentSpineIndex && currentPage >= 0 &&
      currentPage < section->pageCount) {
    visibleTextOffset = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(currentPage));
  }
  if (section && section->isBuilding() && spineIndex == currentSpineIndex) {
    // Free lazy-build cache files before opening progress.bin; X4/SdFat can reject
    // another file open while a still-building EPUB section keeps files open.
    section->releaseBuildFile();
  }
  const bool saved = EpubReaderUtils::saveProgress(*epub, spineIndex, currentPage, pageCount, visibleTextOffset, hold);
  if (saved) {
    progressSavedThisSession = true;
    lastSavedSpineIndex = spineIndex;
    lastSavedPage = currentPage;
    lastSavedPageCount = pageCount;
    const uint32_t positionKey = (static_cast<uint32_t>(spineIndex) << 16) | static_cast<uint16_t>(currentPage);
    progressSaveDebouncer.markPersisted(positionKey, static_cast<uint32_t>(pageCount));
    ReaderProgressShadow::notePersisted(positionKey, static_cast<uint32_t>(pageCount));
  }
  return saved;
}

bool EpubReaderActivity::saveReadingProgress(const bool hold) {
  const bool preview = activeFootnotePreview || !pendingFootnotePreviewAnchor.empty();
  const auto progress = EpubLinkReturnState::readingProgress(
      savedPositions, footnoteDepth, preview, progressSaveDebouncer, lastSavedSpineIndex, lastSavedPageCount);
  if (!progress) return true;
  // No section check: saveProgress() only consults it opportunistically for the
  // visible-text offset, and end-of-book leaves it null with a write still pending.
  return saveProgress(progress->spineIndex, progress->pageNumber, progress->pageCount,
                      /*allowDuringFootnotePreview=*/preview, hold);
}

bool EpubReaderActivity::saveLinkStack() const {
  return EpubLinkReturnState::save(epub->getCachePath(), savedPositions, footnoteDepth,
                                   activeFootnotePreview || !pendingFootnotePreviewAnchor.empty());
}

void EpubReaderActivity::loadLinkStack() {
  EpubLinkReturnState::load(epub->getCachePath(), savedPositions, footnoteDepth, epub->getSpineItemsCount());
}

void EpubReaderActivity::checkpointReadingStatsBeforeRestart() {
  if (!epub || !statsTrackingActive) return;
  // A paused timer (menu, drawer) stays paused: its resume re-arms the page clock.
  const bool timerRunning = pageShownAtMs != 0UL;
  recordCurrentPageReadingTime("restart_checkpoint");
  if (sessionReadingSeconds == 0 && !pendingStatsCommit) {
    if (timerRunning) pageShownAtMs = millis();
    return;  // nothing read since the last save: no SD write
  }
  commitReadingStatsSession();
  pendingStatsCommit = true;
  ReaderExitSave::flushStats();  // held stats from the last close land first
  if (stats.save(epub->getCachePath())) {
    globalStats.save();
    pendingStatsCommit = false;
  } else {
    LOG_ERR("ERS", "Failed to save reading stats before restart");
  }
  // The rest of this sitting is a new session; onExit() commits only that part.
  dailyReadingSession.reset();
  readingSessionDates.reset();
  if (timerRunning) {
    pageShownAtMs = section && !activeFootnotePreview ? millis() : 0UL;
    startDailyReadingInterval();
  }
}

void EpubReaderActivity::saveProgressBeforeRestart() {
  // Runs on the input loop; the render task may be building or swapping `section`,
  // which saveProgress() reads and whose build file it may release.
  RenderLock lock(*this);
  // The stats checkpoint opens SD files before progress.bin; release both builders'
  // handles first (they resume from their saved offsets on the next build tick).
  if (section) section->releaseBuildFile();
  if (nextSection) nextSection->releaseBuildFile();
  checkpointReadingStatsBeforeRestart();
  if (!saveReadingProgress()) {
    LOG_ERR("ERS", "Failed to save progress before restart");
  }
  if (epub && !saveLinkStack()) {
    LOG_ERR("ERS", "Failed to save link return stack before restart");
  }
}

bool EpubReaderActivity::flushProgressForSync() {
  if (!epub) return false;
  saveProgressBeforeRestart();
  EpubReaderUtils::Progress saved;
  // Unreadable here: push anyway and let the job's own check decide.
  return !EpubReaderUtils::loadProgress(*epub, saved, "KOSync") || kosync_auto::movedSinceOpen(epub->getPath(), saved);
}

bool EpubReaderActivity::queueProgressSave(const int spineIndex, const int currentPage, const int pageCount,
                                           const bool forceSave) {
  if (activeFootnotePreview) {
    return true;
  }
  const uint32_t positionKey = (static_cast<uint32_t>(spineIndex) << 16) | static_cast<uint16_t>(currentPage);
  const bool saveDue = progressSaveDebouncer.observe(positionKey, static_cast<uint32_t>(pageCount));
  // A followed link resumes at the last page read, as a normal exit would.
  if (progressSaveDebouncer.hasPending()) {
    ReaderProgressShadow::notePending(positionKey, static_cast<uint32_t>(pageCount));
  }
  if (!saveDue && !forceSave) {
    return true;
  }
  return saveProgress(spineIndex, currentPage, pageCount);
}

bool EpubReaderActivity::ensureGrayscaleStripScratch() {
  if (!renderer.supportsStripGrayscale()) {
    return false;
  }

  const size_t requiredSize =
      static_cast<size_t>(renderer.getDisplayWidthBytes()) * EpubGrayscale::GRAYSCALE_STRIP_ROWS;
  if (grayscaleStripScratch && grayscaleStripScratchSize >= requiredSize) {
    return true;
  }

  releaseGrayscaleStripScratch();
  // About 8 KB at 800-pixel width: too large for the render task stack and
  // runtime-sized, so allocate fallibly once and reuse it while the section is stable.
  grayscaleStripScratchInPsram = psramHeapAvailable();
  grayscaleStripScratch =
      grayscaleStripScratchInPsram ? makePsramByteBufferNoThrow(requiredSize) : makeHeapByteBufferNoThrow(requiredSize);
  if (!grayscaleStripScratch && grayscaleStripScratchInPsram) {
    LOG_ERR("ERS", "OOM: PSRAM grayscale strip scratch (%u bytes); trying default heap",
            static_cast<unsigned>(requiredSize));
    grayscaleStripScratchInPsram = false;
    grayscaleStripScratch = makeHeapByteBufferNoThrow(requiredSize);
  }
  if (!grayscaleStripScratch) {
    LOG_ERR("ERS", "OOM: grayscale strip scratch (%u bytes); falling back to BW snapshot",
            static_cast<unsigned>(requiredSize));
    return false;
  }
  grayscaleStripScratchSize = requiredSize;
  LOG_INF("EPS", "Grayscale strip scratch: bytes=%u pool=%s", static_cast<unsigned>(requiredSize),
          grayscaleStripScratchInPsram ? "psram" : "default");
  return true;
}

void EpubReaderActivity::releaseGrayscaleStripScratch(const bool force) {
  // Indexing needs internal DRAM headroom. A PSRAM-backed strip does not consume
  // that pool, so retain it for the activity lifetime and avoid external churn.
  if (!force && grayscaleStripScratch && grayscaleStripScratchInPsram) return;
  grayscaleStripScratch.reset();
  grayscaleStripScratchSize = 0;
  grayscaleStripScratchInPsram = false;
}

void EpubReaderActivity::cacheCurrentSectionPosition() {
  if (activeFootnotePreview) {
    return;
  }
  cachedSpineIndex = currentSpineIndex;
  cachedChapterPageNumber = section->currentPage;
  cachedTocIndex = section->getTocIndexForPage(section->currentPage);
  cachedChapterTotalPageCount = section->estimatedTotalPages();
  cachedVisibleTextOffset.reset();
  pendingRelayoutReposition = true;
  cachedPageParagraphIndex = UINT16_MAX;
  cachedPageParagraphOffset = 0;
  cachedPageParagraphSpan = 0;
  nextPageNumber = section->currentPage;

  if (section->currentPage >= 0 && section->currentPage < section->pageCount) {
    const uint16_t currentPage = static_cast<uint16_t>(section->currentPage);
    cachedVisibleTextOffset = section->getVisibleTextOffsetForPage(currentPage);
    if (const auto position = section->getParagraphPositionForPage(currentPage)) {
      cachedPageParagraphIndex = position->index;
      cachedPageParagraphOffset = position->offset;
      cachedPageParagraphSpan = position->span;
    }
  }
}

void EpubReaderActivity::prepareCurrentSectionForRelayout() {
  hasStableTextPosition = false;
  pendingStableReadSeconds = 0;
  bookPageEstimate = {};
  if (!section) return;
  cacheCurrentSectionPosition();
}

bool EpubReaderActivity::renderContents(std::unique_ptr<Page> page, const int fontId, const int orientedMarginTop,
                                        const int orientedMarginRight, const int orientedMarginBottom,
                                        const int orientedMarginLeft, const bool updatePanel,
                                        const bool usePrerenderedFrame) {
  // A drawn-ahead frame serves at most this render; any other render may
  // change what the next page should look like.
  clearPrerenderedPage();
  // BW images cover this render only; other screens keep the default mapping.
  struct BwImagesScope {
    explicit BwImagesScope(const uint8_t mode) { DirectPixelWriter::bwImages = mode; }
    ~BwImagesScope() { DirectPixelWriter::bwImages = DirectPixelWriter::BW_IMAGES_OFF; }
  } bwImagesScope([] {
    switch (SETTINGS.imageRendering) {
      case CrossPointSettings::IMAGES_DISPLAY_BW_DARK:
        return DirectPixelWriter::BW_IMAGES_DARK;
      case CrossPointSettings::IMAGES_DISPLAY_BW:
        return DirectPixelWriter::BW_IMAGES_BW;
      case CrossPointSettings::IMAGES_DISPLAY_DITHER:
        return DirectPixelWriter::BW_IMAGES_DITHER;
      default:
        // Night Mode drops gray on image pages, so gray images would show only
        // their B/W pass (every non-white level black): dither them instead.
        return SETTINGS.screenInverted ? DirectPixelWriter::BW_IMAGES_DITHER : DirectPixelWriter::BW_IMAGES_OFF;
    }
  }());
#if CROSSDINK_APP_CAP_TOUCH
  if (mappedInput.hasTouchHardware()) {
    if (!touchReaderPreviewAllocationAttempted) {
      touchReaderPreviewAllocationAttempted = true;
      touchReaderPreviewModel = makeUniqueNoThrow<TouchReaderPreviewModel>();
      if (!touchReaderPreviewModel) {
        LOG_ERR("ERDM", "OOM allocating bounded touch reader preview; keeping the reader background unchanged");
      }
    }
    if (touchReaderPreviewModel &&
        !touchReaderPreviewModel->capture(*page, renderer, fontId, SETTINGS.lineHeightPercent, orientedMarginLeft,
                                          orientedMarginTop)) {
      LOG_DBG("ERDM", "Skipping touch reader preview outside the 8 KiB/256-run snapshot budget");
    }
  }
#endif
  const bool pageHasImages = page->hasImages();
  const bool foregroundBlack = ReaderUtils::readerForegroundBlack();
  bool needsImageGrayscale = pageHasImages && !DirectPixelWriter::bwImages;
  bool needsTextGrayscale = SETTINGS.textAntiAliasing && foregroundBlack && page->hasText() &&
                            !sdFontSystem.fontUsesMonochromeRaster(renderer, fontId, SETTINGS.sdFontFamilyName);

  // The page this render shows, as a kept drawing names it (0: never kept).
  const uint32_t keptKey = updatePanel && !activeFootnotePreview && section
                               ? keptPageKey(renderer, *epub, *section, currentSpineIndex, fontId, orientedMarginTop,
                                             orientedMarginRight, orientedMarginBottom, orientedMarginLeft)
                               : 0;
  // The first page after an open reuses the drawing kept at the last close.
  // Its AA planes stand in for the deferred gray draw (UC8179) only; a page any
  // other gray path would draw is prepared and drawn as usual.
  int16_t keptImgX = 0, keptImgY = 0, keptImgW = 0, keptImgH = 0;
  const bool useKeptPage = keptKey != 0 && !firstPageShown && !usePrerenderedFrame && keptPage.key == keptKey &&
                           keptPage.bw &&
                           ((!needsTextGrayscale && !needsImageGrayscale) ||
                            (keptPage.lsb && keptPage.msb && keptPage.planesText == needsTextGrayscale &&
                             renderer.supportsDeferredGrayscaleBase() && !renderer.supportsStripGrayscale() &&
                             SETTINGS.getRefreshFrequency() > 1 &&
                             (!pageHasImages || (renderer.shouldSkipImageBlanking() && !cleanImageBasePending &&
                                                 page->getImageBoundingBox(keptImgX, keptImgY, keptImgW, keptImgH)))));
  if (useKeptPage) {
    LOG_DBG("ERS", "Reusing kept drawing of spine=%d page=%d (planes=%u)", currentSpineIndex, section->currentPage,
            keptPage.lsb ? 1U : 0U);
  } else if (updatePanel) {
    // Replaced by this render's page once it reaches the panel.
    keptPage.key = 0;
    keptStatus.valid = false;
    keptPage.lsb.reset();
    keptPage.msb.reset();
  }
  // Font prewarm: scan pass accumulates text, then prewarm, then real render.
  // SD fonts depend on the prepared bitmap cache; drawing after a failed
  // prewarm would turn every unavailable glyph into a replacement symbol.
  std::optional<FontCacheManager::PrewarmScope> pageRenderScope;
  if (auto* fcm = renderer.getFontCacheManager()) {
    const auto prewarmVisibleText = [&]() {
      pageRenderScope.emplace(*fcm, FontCacheManager::PreparationPolicy::Normal);
      // A kept page is drawn already: only the status bar needs glyphs.
      if (!useKeptPage) page->renderText(renderer, fontId, orientedMarginLeft, orientedMarginTop);  // scan pass
      // The status-bar title can route to the same SD fallback as the page. Scan
      // it into this batch before rendering so it does not evict page glyphs.
      renderStatusBar();
      if (!pageRenderScope->endScanAndPrewarm()) {
        pageRenderScope.reset();
        return false;
      }
      return true;
    };

    bool prewarmSucceeded = prewarmVisibleText();
    if (!prewarmSucceeded && renderer.isSdCardFont(fontId)) {
      LOG_ERR("ERS",
              "SD-font page prewarm failed (font=%d free=%" PRIu32 " maxAlloc=%" PRIu32
              "); releasing caches and retrying",
              fontId, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
      renderer.releaseSdCardFontForLowMemory(fontId, /*preserveAdvanceTable=*/true);
      prewarmSucceeded = prewarmVisibleText();
    }
    if (!prewarmSucceeded) {
      LOG_ERR("ERS", "Font page prewarm failed after retry (font=%d free=%" PRIu32 " maxAlloc=%" PRIu32 ")", fontId,
              ESP.getFreeHeap(), ESP.getMaxAllocHeap());
      return false;
    }
  }

#if CROSSDINK_APP_CAP_TOUCH
  buildFootnoteTouchTargets(*page, fontId, orientedMarginTop, orientedMarginLeft);
#endif

  const int contentBottom = renderer.getScreenHeight() - orientedMarginBottom;

  // The pending count excludes the page currently being rendered. Decide
  // before checking image caches or materializing image data, so an
  // intermediate queued page can use placeholders instead of doing I/O that
  // the final page will immediately replace.
  bool deferQueuedTurnRendering = false;
  if (updatePanel) {
    const bool canDeferRendering = needsTextGrayscale || pageHasImages;
    if (canDeferRendering && pendingManualPageTurns.hasPending()) {
      queuedTurnRendering.beginDecision();
      deferQueuedTurnRendering = queuedTurnRendering.finishDecision(pendingManualPageTurns.hasPending());
    } else {
      queuedTurnRendering.clear();
    }
  }
  bool deferImageLoading = deferQueuedTurnRendering && pageHasImages;
  if (deferQueuedTurnRendering) {
    needsTextGrayscale = false;
  }
  if (deferImageLoading) {
    needsImageGrayscale = false;
  }
  // A prefetch this page no longer neighbours (a jump, or a turn away from it)
  // stops at its next chunk; nothing waits for it here.
  // A neighbouring chapter's prefetch (its first page from our last, its last page from our first) is kept too.
  const bool prefetchingOtherChapter =
      (imageCacheWorker.spine == currentSpineIndex + 1 && imageCacheWorker.pageIndex == 0 &&
       section->currentPage + 1 >= static_cast<int>(section->pageCount)) ||
      (imageCacheWorker.spine == currentSpineIndex - 1 && section->currentPage == 0);
  if (imageCacheWorker.task && !prefetchingOtherChapter &&
      (imageCacheWorker.spine != currentSpineIndex || imageCacheWorker.pageIndex < section->currentPage - 1 ||
       imageCacheWorker.pageIndex > section->currentPage + 1)) {
    imageCacheWorker.cancel.store(true);
  }
  // A finished background job's caches (or failures) apply to this render.
  joinImageCacheWorker(/*cancel=*/false);
  bool pageHasImagesNeedingDecode =
      !useKeptPage && !deferImageLoading && pageHasImages && page->hasImagesNeedingDecode();
  // Missing image caches are built off this task; the page shows placeholders
  // (and skips AA, which would draw the images) until the worker asks for a
  // redraw. Input and overlays stay live meanwhile.
  bool imagesLoadingInBackground = false;
  if (updatePanel && pageHasImagesNeedingDecode &&
      // cppcheck-suppress knownConditionTrueFalse ; single-core configs compile the worker out
      startImageCacheWorker(*page, orientedMarginLeft, orientedMarginTop, currentSpineIndex, section->currentPage)) {
    imagesLoadingInBackground = true;
    pageHasImagesNeedingDecode = false;
    deferImageLoading = true;
    needsImageGrayscale = false;
    needsTextGrayscale = false;
  }

  if (updatePanel) {
    // First-page glyph and image checks can be slower than opening the book.
    // Clear a newly drawn popup before composing the page; no second buffer is needed.
    if (showOpeningFeedback()) renderer.clearScreen(ReaderUtils::readerBackgroundColor());
    openingFeedback.finish();
  }

  const auto finalizeBufferComposition = [&]() {
    drawClippingHighlights(*page, fontId, orientedMarginTop, orientedMarginLeft);
    drawPublisherPageMarkers(renderer, *page, orientedMarginTop, contentBottom, foregroundBlack);
#if CROSSDINK_APP_CAP_TOUCH
    if (activeFootnotePreview) {
      TouchHeaderBackButton::draw(renderer, TouchHeaderBackButton::headerRect(renderer, mappedInput), tr(STR_FOOTNOTES),
                                  /*readerContext=*/true);
    }
#endif
  };

  const auto composePageBuffer = [&]() {
    if (useKeptPage) {
      // Composed as below, highlights and markers included, with images.
      memcpy(renderer.getFrameBuffer(), keptPage.bw.get(), renderer.getBufferSize());
      return;
    }
    if (deferImageLoading) {
      page->renderWithImagePlaceholders(renderer, fontId, orientedMarginLeft, orientedMarginTop, foregroundBlack,
                                        /*renderCachedImages=*/imagesLoadingInBackground);
    } else {
      page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop, foregroundBlack);
    }
    finalizeBufferComposition();
  };

  const auto composeGrayscaleBuffer = [&]() {
    if (needsTextGrayscale) {
      page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop, foregroundBlack);
    } else {
      page->renderImages(renderer, fontId, orientedMarginLeft, orientedMarginTop);
    }
    finalizeBufferComposition();
  };
  if (updatePanel && pageHasImagesNeedingDecode) {
    page->renderWithImagePlaceholders(renderer, fontId, orientedMarginLeft, orientedMarginTop, foregroundBlack);
    finalizeBufferComposition();
    renderStatusBar();
    PerfLog::noteRenderDrawn();
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    renderer.clearScreen(ReaderUtils::readerBackgroundColor());
  }
  if (pageHasImages && !deferImageLoading && !useKeptPage) {
    // Show the new page's placeholders before ZIP extraction or sidecar
    // materialization. The loan can overwrite the framebuffer, so rebuild
    // the complete page after returning it; the panel keeps the preview.
    GfxRenderer::FrameBufferLoan loan(renderer);
    page->prepareImageCaches();
    loan.end();
    renderer.clearScreen(ReaderUtils::readerBackgroundColor());
  }
  // Image loading must be decided before composition, while text AA can wait
  // until the last point before choosing a grayscale base. This also catches a
  // successor tap that arrived while the page was preparing its image caches.
  if (!deferQueuedTurnRendering && pendingManualPageTurns.hasPending()) {
    queuedTurnRendering.beginDecision();
    if (queuedTurnRendering.finishDecision(pendingManualPageTurns.hasPending())) {
      deferQueuedTurnRendering = true;
      deferImageLoading = pageHasImages;
      needsTextGrayscale = false;
      needsImageGrayscale = false;
    }
  }
  PerfLog::notePagePath(useKeptPage ? "kept" : usePrerenderedFrame ? "pre" : "draw");
  if (usePrerenderedFrame) {
    // Drawn by prerenderNextPage() with the same composition (no images).
    memcpy(renderer.getFrameBuffer(), prerenderFrameBuffer.get(), renderer.getBufferSize());
  } else {
    composePageBuffer();
  }
  // Kept for a reopen on this page; named once it reaches the panel. Not a
  // placeholder page, nor one whose failed image a fresh session would retry.
  bool pageKept = false;
  if (keptKey != 0 && !useKeptPage && !deferImageLoading &&
      !(pageHasImages && ImageBlock::hasSessionRenderFailures()) && psramHeapAvailable()) {
    if (!keptPage.bw) keptPage.bw = makePsramByteBufferNoThrow(renderer.getBufferSize());
    if (keptPage.bw) {
      memcpy(keptPage.bw.get(), renderer.getFrameBuffer(), renderer.getBufferSize());
      pageKept = true;
    }
  }
  renderStatusBar(pageKept);
  if (pendingBookmarkFeedback) {
    const char* msg = tr(STR_BOOKMARK_ADDED);
    switch (bookmarkFeedbackType) {
      case BookmarkFeedbackType::Added:
        msg = tr(STR_BOOKMARK_ADDED);
        break;
      case BookmarkFeedbackType::Removed:
        msg = tr(STR_BOOKMARK_REMOVED);
        break;
      case BookmarkFeedbackType::LimitReached:
        msg = tr(STR_BOOKMARK_LIMIT_REACHED);
        break;
    }
    Toast::draw(renderer, msg, ReaderUtils::readerForegroundBlack());
  }
  if (pendingCompletedFeedback) {
    const char* msg = completedFeedbackIsFinished ? tr(STR_MARKED_FINISHED) : tr(STR_MARKED_UNFINISHED);
    Toast::draw(renderer, msg, ReaderUtils::readerForegroundBlack());
  }
  if (pendingTiltPageTurnFeedback) {
    const char* msg = homeButtonInReaderFeedback
                          ? (tiltPageTurnFeedbackEnabled ? tr(STR_HOME_BUTTON_ENABLED) : tr(STR_HOME_BUTTON_DISABLED))
                          : (tiltPageTurnFeedbackEnabled ? tr(STR_TILT_TO_TURN_ON) : tr(STR_TILT_TO_TURN_OFF));
    Toast::draw(renderer, msg, ReaderUtils::readerForegroundBlack());
  }
  if (pendingSafeModeToast) {
    drawRenderModeToastBuffer(tr(STR_SAFE_MODE));
  } else if (pendingRenderModeToast) {
    drawRenderModeToastBuffer(labelForRenderModeToast(normalizeRenderMode(renderModeToastMode)));
  }
  if (!updatePanel) {
    return true;
  }
  // The page buffer may have been composed before the input loop observed a
  // successor. Do not submit that transient buffer to the panel; the next
  // queued turn will either be skipped or display the final destination.
  if (pendingManualPageTurns.hasPending()) {
    queuedTurnRendering.markDeferred();
    pageShownAtMs = 0UL;
    return true;
  }
  // This page reaches the panel: Ghost Busters follow the first one after opening.
  ghostBustersRequested = !firstPageShown;
  // Set by inkKeptPageEarly() for this open's first page only.
  const uint32_t earlyHash = firstPageShown ? 0 : earlyInkHash.exchange(0);
  firstPageShown = true;
  if (pageKept) {
    keptPage.key = keptKey;
    // A reopen inks it early only where this page goes out as the plain Fast refresh below.
    keptStatus.valid = keptStatus.filled && !pageHasImages && !needsTextGrayscale && !automaticPageTurnActive &&
                       !activeFootnotePreview;
  }
  // Input can arrive while the page and status bar are being composed. Make
  // one final decision immediately before selecting the grayscale path so a
  // queued successor never starts an AA pass for this transient page.
  if (!deferQueuedTurnRendering && pendingManualPageTurns.hasPending()) {
    queuedTurnRendering.beginDecision();
    if (queuedTurnRendering.finishDecision(pendingManualPageTurns.hasPending())) {
      needsTextGrayscale = false;
      needsImageGrayscale = false;
    }
  }
  const bool needsAnyGrayscale = needsTextGrayscale || needsImageGrayscale;
  // UC8179 (X4 Pro) runs every gray page as direct gray, which drives each
  // pixel absolutely: the page cleans itself, so the cadence Half is only an
  // extra flash. Restart the countdown instead (a manual Refresh, <0, still runs).
  const bool grayCadenceDue = needsAnyGrayscale && pagesUntilFullRefresh >= 0 && pagesUntilFullRefresh <= 1 &&
                              renderer.shouldSkipImageBlanking();
  // Noflash holds B/W over the Fast base; gray image pages ghost that way (b95d17a), so they swing
  // fully. B/W images carry no gray (their planes skip them), so those pages hold in Sharpflash too:
  // only text AA is left, and a per-page flash there is what B/W images are picked to avoid.
  // The full swing owed after open/cover is spent only by a page that runs a gray pass. Held pixels
  // never clean themselves, so a due cadence also swings fully (one balanced flash every N pages).
  const bool grayImages = pageHasImages && !DirectPixelWriter::bwImages;
  if (updatePanel) {
    PerfLog::noteRenderDrawn();  // the refreshes below block inside render(): split render from ink here
    renderer.setSmoothGray((SETTINGS.textAntiAliasing == CrossPointSettings::TEXT_AA_SMOOTH || pageHasImages) &&
                           !grayImages && !smoothFullSwingPending && !grayCadenceDue);
    // Night mode: text AA only. Image pages keep their polarity-preserved B/W
    // images and no gray, as before (the panel-polarity fold would negate them).
    renderer.setInvertedTextGray(!pageHasImages);
    if (needsAnyGrayscale) smoothFullSwingPending = false;
  }
  if (grayCadenceDue) {
    pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
  }
  const bool tiledGrayscale = needsAnyGrayscale && renderer.supportsStripGrayscale();
  const bool overlapRefresh =
      tiledGrayscale && !pageHasImages && pagesUntilFullRefresh > 1 && renderer.supportsAsyncGrayscaleBase();
  // X4 Pro (UC8179): no strip uploads, but its base transition can run in the
  // background. Render both AA planes into PSRAM while it does, so the BW
  // snapshot/restore and the post-base plane renders drop out of the turn.
  HeapByteBuffer deferredLsbPlane;
  HeapByteBuffer deferredMsbPlane;
  // A kept page brings its planes drawn.
  bool keptPlanesDrawn = false;
  const auto allocateDeferredPlanes = [&]() {
    if (useKeptPage && keptPage.lsb && keptPage.msb) {
      deferredLsbPlane = std::move(keptPage.lsb);
      deferredMsbPlane = std::move(keptPage.msb);
      keptPlanesDrawn = true;
      return true;
    }
    return ReaderUtils::allocateDeferredGrayscalePlanes(renderer, deferredLsbPlane, deferredMsbPlane);
  };
  bool deferredGrayscaleBase = needsTextGrayscale && !tiledGrayscale && !pageHasImages && pagesUntilFullRefresh > 1 &&
                               renderer.supportsDeferredGrayscaleBase() && allocateDeferredPlanes();
  bool baseRefreshPending = false;
  int16_t imgX = 0, imgY = 0, imgW = 0, imgH = 0;
  const bool hasImageBox = pageHasImages && page->getImageBoundingBox(imgX, imgY, imgW, imgH);
  // Completed image gray planes leave charge in the image region that a plain
  // fast diff on the next page can't clear, so text or a new image there
  // ghosts (#2190). Force the next page onto the HALF ghost-cleanup path.
  const auto markGrayscaleShown = [&]() {
    if (needsImageGrayscale) {
      // UC8179 leaves its direct gray with a balanced DU paint of every pixel,
      // which clears the residue: a forced Half there is only an extra flash.
      if (!renderer.shouldSkipImageBlanking()) pagesUntilFullRefresh = 1;
      grayImageOnPanel = {currentSpineIndex, section ? section->currentPage : -1, imgX, imgY, imgW, imgH};
    }
  };
  // BW images with no text AA draw no gray at all: refresh like a plain text
  // page. A gray base with nothing after it may never reach the panel (UC8179
  // skips the base over direct gray and waits for the gray pass).
  if (pageHasImages && !deferImageLoading && (needsAnyGrayscale || !DirectPixelWriter::bwImages)) {
    // Keep the legacy blank/base sequence unless the controller can transition
    // directly to the complete image base.
    if (hasImageBox) {
      const bool directImageBase = renderer.shouldSkipImageBlanking();
      // Redrawing the page whose image gray is already on the panel (an overlay
      // closed over it) meets the same residue under the same image: no cleanup.
      const GrayImageOnPanel thisPage{currentSpineIndex, section ? section->currentPage : -1, imgX, imgY, imgW, imgH};
      const bool sameGrayImage = directImageBase && !cleanImageBasePending && grayImageOnPanel == thisPage;
      // A countdown at or below one means a cleanup is due: the previous
      // image page finished its grayscale pass and left gray residue (#2190),
      // or the refresh cadence ran out. UC8179 skips the blank/FAST pass, so
      // run the strong cleanup there instead of fading straight from that
      // residue to the new image. Other controllers already clear the image
      // area with blank+FAST (HALF sets particles too firmly for the gray LUT).
      const bool cleanBase = cleanImageBasePending || (directImageBase && pagesUntilFullRefresh <= 1 && !sameGrayImage);
      // UC8179's base waveform transitions directly from the displayed page.
      // Keep blanking for other controllers and for a pending strong cleanup.
      const bool blankImage = !directImageBase || cleanBase;
      if (blankImage) {
        renderer.fillRect(imgX + orientedMarginLeft, imgY + orientedMarginTop, imgW, imgH, false);
      }
      if (cleanBase) {
        renderer.displayBuffer(ReaderUtils::cleanupRefreshMode(pagesUntilFullRefresh));
        cleanImageBasePending = false;
        pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
      }
      if (!directImageBase) {
        renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      }
      if (blankImage) {
        // Restore the composed image after legacy blanking or strong cleanup.
        composePageBuffer();
      }
      // The restored image frame becomes the base for the grayscale image
      // planes below. On X3, use the same grayscale-aware base waveform as
      // text-only grayscale turns; other panels keep the FAST fallback behavior.
      // X4 Pro: run that base in the background and render the AA planes
      // into PSRAM meanwhile, as text pages do.
      deferredGrayscaleBase = directImageBase && !cleanBase && needsAnyGrayscale && !tiledGrayscale &&
                              renderer.supportsDeferredGrayscaleBase() && allocateDeferredPlanes();
      if (deferredGrayscaleBase) {
        baseRefreshPending = renderer.displayGrayscaleBaseAsync(HalDisplay::FAST_REFRESH);
      } else {
        renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);
      }
      // B/W images leave no gray residue to schedule a cleanup, so the page
      // counts toward the cadence like a text page (and as it does with AA off).
      if (!grayImages && !cleanBase) pagesUntilFullRefresh--;
    } else {
      renderer.displayBuffer(ReaderUtils::cleanupRefreshMode(pagesUntilFullRefresh));
      pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
    }
    // A gray image's own page doesn't count toward the full refresh cadence. The
    // cleanup for its gray residue is scheduled only once the grayscale pass
    // below reaches the panel (markGrayscaleShown), so quickly skipped image
    // pages stay flash-free.
  } else if (needsAnyGrayscale) {
    // As below, the worker draws the next page's B/W frame offscreen while the
    // base waveform and the AA planes run here. Its kick loads the page from
    // SD, so async bases start first and blocking ones after the kick.
    if (pagesUntilFullRefresh <= 1) {
      if (!activeFootnotePreview) kickDrawAhead();
      // Cleanup turns still need the stronger HALF pass, but X3 grayscale overlays settle better if the OEM
      // precondition step runs before the gray planes are written.
      renderer.displayBuffer(ReaderUtils::cleanupRefreshMode(pagesUntilFullRefresh));
      renderer.preconditionGrayscale();
      pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
    } else if (overlapRefresh) {
      ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh, /*async=*/true);
      if (!activeFootnotePreview) kickDrawAhead();
    } else if (deferredGrayscaleBase) {
      // Same base waveform as below, left running while the AA planes render.
      baseRefreshPending = renderer.displayGrayscaleBaseAsync(HalDisplay::FAST_REFRESH);
      if (!activeFootnotePreview) kickDrawAhead();
      pagesUntilFullRefresh--;
    } else {
      if (!activeFootnotePreview) kickDrawAhead();
      // Use the grayscale-aware base waveform so the first visible pass is
      // closer to the final anti-aliased result instead of flashing darker
      // text first and softening after the grayscale overlay.
      renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);
      pagesUntilFullRefresh--;
    }
  } else {
    // The worker draws the next page into PSRAM on the other core while this
    // send and its waveform block the render task.
    const bool earlyInkShown = earlyHash != 0 && pagesUntilFullRefresh > 1 && frameHash(renderer) == earlyHash;
    if (!activeFootnotePreview) kickDrawAhead();
    if (earlyInkShown) {
      // inkKeptPageEarly() already put these exact pixels on the panel with this Fast refresh.
      LOG_DBG("ERS", "Early ink matches the first page: no second refresh");
      pagesUntilFullRefresh--;
    } else {
      if (earlyHash != 0) LOG_DBG("ERS", "First page differs from the early ink: refreshing");
      ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
    }
  }
  // A kept page skipped the glyph and image preparation any gray draw needs.
  // If its planes didn't serve, leave the page B/W: loop() redraws it with AA.
  if (useKeptPage && needsAnyGrayscale && !keptPlanesDrawn) cancelGrayscalePass("kept page");
  if (deferredGrayscaleBase) {
    // Planes carry page text only, like the tiled pass: the framebuffer must
    // stay untouched until the base refresh finishes.
    const auto renderDeferredPlane = [&](const GfxRenderer::RenderMode mode, uint8_t* plane) {
      renderer.setRenderMode(mode);
      renderer.beginStripTarget(plane, 0, renderer.getDisplayHeight());
      renderer.clearScreen(0x00);
      if (needsTextGrayscale) {
        page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop, foregroundBlack);
      } else {
        page->renderImages(renderer, fontId, orientedMarginLeft, orientedMarginTop);
      }
      renderer.endStripTarget();
    };
    bool cancelled = grayscalePassCancelled("deferred-start");
    const bool pairPlanes = EpubGrayscale::pairTextPlanes(renderer, *page, needsTextGrayscale);
    if (!cancelled && !keptPlanesDrawn && pairPlanes) {
      renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
      renderer.beginGrayPairTarget(deferredLsbPlane.get(), deferredMsbPlane.get());
      renderer.clearScreen(0x00);
      page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop, foregroundBlack);
      renderer.endStripTarget();
      cancelled = grayscalePassCancelled("deferred-pair");
    }
    if (!cancelled && !keptPlanesDrawn && !pairPlanes) {
      renderDeferredPlane(GfxRenderer::GRAYSCALE_LSB, deferredLsbPlane.get());
      cancelled = grayscalePassCancelled("deferred-lsb");
    }
    if (!cancelled && !keptPlanesDrawn && !pairPlanes) {
      renderDeferredPlane(GfxRenderer::GRAYSCALE_MSB, deferredMsbPlane.get());
      cancelled = grayscalePassCancelled("deferred-msb");
    }
    renderer.setRenderMode(GfxRenderer::BW);
    // Most of the ~670 ms base waveform is still running: warm the next page's
    // SD-font glyphs now rather than after the idle delay.
    if (baseRefreshPending && !activeFootnotePreview && !automaticPageTurnActive) {
      prewarmNextPageFonts("Refresh");
    }
    renderer.waitRefreshComplete();
    if (!cancelled && !grayscalePassCancelled("deferred-base")) {
      renderer.copyGrayscalePlanes(deferredLsbPlane.get(), deferredMsbPlane.get());
      renderer.displayGrayBuffer();
      markGrayscaleShown();
      if (pageKept || useKeptPage) {
        keptPage.lsb = std::move(deferredLsbPlane);
        keptPage.msb = std::move(deferredMsbPlane);
        keptPage.planesText = needsTextGrayscale;
      }
    }
    renderer.cleanupGrayscaleWithFrameBuffer();
    return true;
  }
  if (needsAnyGrayscale) {
    ensureGrayscaleStripScratch();
  }
  bool tiledGrayscaleShown = false;
  if (EpubGrayscale::runTiledGrayscalePass(
          renderer, *page, fontId, orientedMarginLeft, orientedMarginTop, foregroundBlack, needsTextGrayscale,
          needsImageGrayscale, grayscaleStripScratch.get(), grayscaleStripScratchSize, overlapRefresh,
          [](void* context, const char* checkpoint) {
            return static_cast<EpubReaderActivity*>(context)->grayscalePassCancelled(checkpoint);
          },
          this, &tiledGrayscaleShown)) {
    if (tiledGrayscaleShown) {
      markGrayscaleShown();
    }
    return true;
  }

  // A turn queued during the base refresh cancels AA anyway: skip the ~60 ms BW
  // snapshot and only re-sync the controller baseline, as restoreBwBuffer() would.
  if (needsAnyGrayscale && grayscalePassCancelled("legacy-base")) {
    renderer.cleanupGrayscaleWithFrameBuffer();
    return true;
  }
  // Save bw buffer to reset buffer state after grayscale data sync
  const bool storedBwBuffer = needsAnyGrayscale && renderer.storeBwBuffer();
  const bool canApplyGrayscale = needsAnyGrayscale && storedBwBuffer;
  const auto queuedTurnArrived = [this](const char* checkpoint) { return grayscalePassCancelled(checkpoint); };
  if (needsAnyGrayscale && !storedBwBuffer) {
    LOG_ERR("ERS", "Skipping grayscale enhancement: failed to store BW backup");
  }

  // grayscale rendering
  if (canApplyGrayscale) {
    if (queuedTurnArrived("legacy-start")) {
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.restoreBwBuffer();
      return true;
    }
    renderer.clearScreen(0x00);
    renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
    composeGrayscaleBuffer();
    if (queuedTurnArrived("legacy-lsb")) {
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.restoreBwBuffer();
      return true;
    }
    renderer.copyGrayscaleLsbBuffers();

    // Render and copy to MSB buffer
    if (queuedTurnArrived("legacy-lsb-copy")) {
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.restoreBwBuffer();
      return true;
    }
    renderer.clearScreen(0x00);
    renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
    composeGrayscaleBuffer();
    if (queuedTurnArrived("legacy-msb")) {
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.restoreBwBuffer();
      return true;
    }
    renderer.copyGrayscaleMsbBuffers();

    // display grayscale part
    if (queuedTurnArrived("legacy-display")) {
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.restoreBwBuffer();
      return true;
    }
    renderer.displayGrayBuffer();
    markGrayscaleShown();
    renderer.setRenderMode(GfxRenderer::BW);
    // restore the bw data
    renderer.restoreBwBuffer();
  } else {
    if (storedBwBuffer) {
      // Restore the BW data when we skipped grayscale entirely.
      renderer.restoreBwBuffer();
    }
  }
  return true;
}

#if CROSSDINK_APP_CAP_TOUCH
void EpubReaderActivity::buildFootnoteTouchTargets(const Page& page, const int fontId, const int orientedMarginTop,
                                                   const int orientedMarginLeft) {
  currentPageFootnoteTouchTargets.fill({});
  if (activeFootnotePreview || currentPageFootnotes.empty()) return;
  currentPageFootnoteTouchTargets =
      buildFootnoteLinkTargets(page, currentPageFootnotes, renderer, fontId, orientedMarginTop, orientedMarginLeft);
}

bool EpubReaderActivity::handleTouchFootnoteLink(const int touchX, const int touchY) {
  if (!mappedInput.hasTouch() || RenderLock::peek() || activeFootnotePreview || currentPageFootnotes.empty()) {
    return false;
  }

  int bestIndex = -1;
  int64_t bestDistance = std::numeric_limits<int64_t>::max();
  const int screenWidth = renderer.getScreenWidth();
  const int screenHeight = renderer.getScreenHeight();
  for (size_t i = 0; i < currentPageFootnotes.size() && i < currentPageFootnoteTouchTargets.size(); ++i) {
    const auto& target = currentPageFootnoteTouchTargets[i];
    if (target.width <= 0 || target.height <= 0) continue;

    const int expandedWidth = std::max<int>(target.width, TOUCH_FOOTNOTE_TARGET_SIZE);
    const int expandedHeight = std::max<int>(target.height, TOUCH_FOOTNOTE_TARGET_SIZE);
    const int left = std::max(
        0, std::min(target.x - (expandedWidth - target.width) / 2, screenWidth - std::min(screenWidth, expandedWidth)));
    const int top = std::max(0, std::min(target.y - (expandedHeight - target.height) / 2,
                                         screenHeight - std::min(screenHeight, expandedHeight)));
    const int right = std::min(screenWidth, left + expandedWidth);
    const int bottom = std::min(screenHeight, top + expandedHeight);
    if (touchX < left || touchX >= right || touchY < top || touchY >= bottom) continue;

    const int centerX = target.x + target.width / 2;
    const int centerY = target.y + target.height / 2;
    const int64_t deltaX = static_cast<int64_t>(touchX) - centerX;
    const int64_t deltaY = static_cast<int64_t>(touchY) - centerY;
    const int64_t distance = deltaX * deltaX + deltaY * deltaY;
    if (distance < bestDistance) {
      bestDistance = distance;
      bestIndex = static_cast<int>(i);
    }
  }

  if (bestIndex < 0) return false;
  navigateToHref(currentPageFootnotes[bestIndex].href, true, /*preferFootnotePreview=*/true);
  return true;
}
#endif

void EpubReaderActivity::drawClippingHighlights(const Page& page, const int fontId, const int orientedMarginTop,
                                                const int orientedMarginLeft) const {
  if (!section || !CLIPPINGS.hasClippings() || renderer.getRenderMode() != GfxRenderer::BW) {
    return;
  }

  // The BW frame owns the dithered marker and its redrawn black text. Repeating
  // that marker in the grayscale anti-aliasing planes overlays gray pixels on
  // the glyphs and makes a saved clipping look washed out.

  // Bounded to 256 bytes; keep rendering allocation-free.
  std::array<ClippingPageMatch, CLIPPING_MAX_PAGE_MATCHES> matches;
  uint16_t matchCount = 0;
  if (section->pageCount == 0 || section->currentPage < 0 || section->currentPage >= section->pageCount) {
    return;
  }
  const auto currentPage = static_cast<uint16_t>(section->currentPage);
  const uint16_t currentPageCount = section->pageCount;
  const uint32_t currentClippingLayoutSignature = clippingWordLayoutSignature(section->layoutSignature());
  const auto& clippings = CLIPPINGS.getClippings();
  for (size_t index = 0; index < clippings.size(); ++index) {
    const Clipping& clipping = clippings[index];
    if (clipping.spineIndex != static_cast<uint16_t>(currentSpineIndex)) continue;
    ClippingPageMatch match;
    bool found = false;
    if (clippingHasSourceRange(clipping)) {
      found = findClippingSourceRangeOnPage(page, clipping, match);
    } else if (clippingStoredRangeMatchesLayout(clipping, currentPageCount, currentClippingLayoutSignature)) {
      found = findClippingStoredRangeOnPage(page, clipping, currentPage, currentPageCount, match);
      if (found) {
        cacheClippingSourceRangeOnPage(page, index, clipping, currentPage, match);
        found = clippingHasSourceRange(clipping) ||
                clippingStoredRangeMatchesLayout(clipping, currentPageCount, currentClippingLayoutSignature);
      }
    }
    if (found) {
      matches[matchCount++] = match;
      if (matchCount >= matches.size()) break;
    }
  }
  if (matchCount == 0) {
    return;
  }

  const auto isHighlightedWord = [&matches, matchCount](const uint16_t pageWordIndex, const PageTextLine& line,
                                                        const uint16_t blockWordIndex) {
    for (uint16_t matchIndex = 0; matchIndex < matchCount; ++matchIndex) {
      if (matches[matchIndex].sourceEnd != UINT32_MAX) {
        const auto source = line.block->wordSourceRange(blockWordIndex);
        if (source.valid() && source.start < matches[matchIndex].sourceEnd &&
            source.end > matches[matchIndex].sourceStart)
          return true;
        continue;
      }
      if (pageWordIndex >= matches[matchIndex].startWord && pageWordIndex <= matches[matchIndex].endWord &&
          ClippingHighlightGeometry::matchesTableSelection(matches[matchIndex].tableSelection, line.tableSelection)) {
        return true;
      }
    }
    return false;
  };

  ClippingHighlightGeometry::WordRect previousHighlight;
  const TextBlock* previousHighlightBlock = nullptr;
  bool hasPreviousHighlight = false;
  forEachVisiblePageWord(page, [&](const uint16_t pageWordIndex, const PageTextLine& line, const TextBlock& block,
                                   const size_t i) {
    if (!isHighlightedWord(pageWordIndex, line, i)) {
      hasPreviousHighlight = false;
      return true;
    }

    if (i >= block.wordCount()) {
      return true;
    }

    const auto wordIndex = static_cast<uint16_t>(i);
    const char* wordText = block.visibleWordText(wordIndex);
    const bool hasEmSpace = hasEmSpacePrefix(wordText);
    const int lineFontId = block.wordFontId(renderer, fontId, wordIndex);
    const auto textStyle = static_cast<EpdFontFamily::Style>(block.wordStyle(wordIndex) & ~EpdFontFamily::UNDERLINE);
    const int skipX = hasEmSpace ? renderer.getTextAdvanceX(lineFontId, "\xe2\x80\x83", textStyle) : 0;
    const PageWordGeometry geometry = pageWordGeometry(renderer, fontId, line, block, wordIndex);
    const int wordX = orientedMarginLeft + line.xPos + geometry.xOffset + skipX;
    // Keep the marker on the font's line box, not in the leading above a
    // tightly spaced line.
    const auto band =
        ClippingHighlightGeometry::lineBand(orientedMarginTop + line.yPos, block.maxLineHeight(renderer, fontId),
                                            line.lineHeight, SETTINGS.lineHeightPercent);
    const int wordY = band.y;
    int wordW = geometry.width - skipX;
    const int wordH = band.height;
    if (wordIndex + 1 < block.wordCount()) {
      const uint16_t nextIndex = static_cast<uint16_t>(wordIndex + 1);
      const char* nextWordText = block.wordText(nextIndex);
      const bool nextHasEmSpace = hasEmSpacePrefix(nextWordText);
      const auto nextTextStyle =
          static_cast<EpdFontFamily::Style>(block.wordStyle(nextIndex) & ~EpdFontFamily::UNDERLINE);
      const int nextSkipX = nextHasEmSpace ? renderer.getTextAdvanceX(lineFontId, "\xe2\x80\x83", nextTextStyle) : 0;
      const PageWordGeometry nextGeometry = pageWordGeometry(renderer, fontId, line, block, nextIndex);
      const int nextWordX = orientedMarginLeft + line.xPos + nextGeometry.xOffset + nextSkipX;
      if (isHighlightedWord(pageWordIndex + 1, line, nextIndex) && nextWordX > wordX + wordW) {
        wordW = nextWordX - wordX;
      } else if (nextWordX > wordX && wordW > nextWordX - wordX) {
        wordW = nextWordX - wordX;
      }
    }
    if (wordW > 0) {
      const bool clipped = line.clipWidth > 0 && line.clipHeight > 0;
      if (clipped) {
        renderer.beginTextClip(orientedMarginLeft + line.clipX, orientedMarginTop + line.clipY, line.clipWidth,
                               line.clipHeight);
      }
      const ClippingHighlightGeometry::WordRect currentHighlight{pageWordIndex, wordX, wordY, wordW, wordH};
      ClippingHighlightGeometry::GapRect gap;
      // No-break spaces are stored as hidden layout words. Bridge to the next
      // visible word in the same line even when that hidden token interrupted
      // the immediate-word lookahead above.
      if (hasPreviousHighlight && previousHighlightBlock == &block &&
          ClippingHighlightGeometry::gapBetweenAdjacentWords(previousHighlight, currentHighlight, gap)) {
        renderer.fillRectDither(gap.x, gap.y, gap.width, gap.height, Color::LightGray);
      }
      renderer.fillRectDither(wordX, wordY, wordW, wordH, Color::LightGray);
      if (clipped) renderer.endTextClip();
      previousHighlight = currentHighlight;
      previousHighlightBlock = &block;
      hasPreviousHighlight = true;
    } else {
      hasPreviousHighlight = false;
    }
    return true;
  });

  // Paint every marker before restoring text: at tight spacing a marker can
  // cover a neighboring line's glyphs, such as an unselected descender. Redraw
  // the lines in the reader's own foreground so dark mode keeps white text.
  const bool foregroundBlack = ReaderUtils::readerForegroundBlack();
  forEachPageTextLine(page, [&](const PageTextLine& line) {
    const bool clipped = line.clipWidth > 0 && line.clipHeight > 0;
    if (clipped) {
      renderer.beginTextClip(orientedMarginLeft + line.clipX, orientedMarginTop + line.clipY, line.clipWidth,
                             line.clipHeight);
    }
    line.block->render(renderer, fontId, orientedMarginLeft + line.xPos, orientedMarginTop + line.yPos,
                       foregroundBlack);
    if (clipped) renderer.endTextClip();
    return true;
  });

  // A saved clipping always uses black text on its light-gray marker; in dark
  // mode the ordinary white foreground would fade into it.
  const TextBlock* baselineBlock = nullptr;
  int baseline = 0;
  forEachVisiblePageWord(page, [&](const uint16_t pageWordIndex, const PageTextLine& line, const TextBlock& block,
                                   const size_t i) {
    if (i >= block.wordCount() || !isHighlightedWord(pageWordIndex, line, static_cast<uint16_t>(i))) return true;
    const auto wordIndex = static_cast<uint16_t>(i);
    const char* wordText = block.visibleWordText(wordIndex);
    const bool hasEmSpace = hasEmSpacePrefix(wordText);
    const char* visibleText = wordText + (hasEmSpace ? 3 : 0);
    const int lineFontId = block.wordFontId(renderer, fontId, wordIndex);
    const auto textStyle = static_cast<EpdFontFamily::Style>(block.wordStyle(wordIndex) & ~EpdFontFamily::UNDERLINE);
    const int skipX = hasEmSpace ? renderer.getTextAdvanceX(lineFontId, "\xe2\x80\x83", textStyle) : 0;
    const PageWordGeometry geometry = pageWordGeometry(renderer, fontId, line, block, wordIndex);
    const int wordX = orientedMarginLeft + line.xPos + geometry.xOffset + skipX;
    if (baselineBlock != &block) {
      baselineBlock = &block;
      baseline = block.maxAscender(renderer, fontId);
    }
    const int textY = orientedMarginTop + line.yPos + block.wordYOffset(renderer, fontId, wordIndex, baseline);
    const bool clipped = line.clipWidth > 0 && line.clipHeight > 0;
    if (clipped) {
      renderer.beginTextClip(orientedMarginLeft + line.clipX, orientedMarginTop + line.clipY, line.clipWidth,
                             line.clipHeight);
    }
    // Match TextBlock::render()'s Focus Reading split. The prewarm pass
    // loaded the leading run as bold, so redrawing it as regular here can
    // miss the glyph bitmap for SD-card fonts and show replacement marks.
    const uint8_t focusBoundary = block.focusBoundary(wordIndex);
    const uint16_t wordLength = block.visibleWordTextLen(wordIndex);
    const int fullWordX = orientedMarginLeft + line.xPos + geometry.xOffset;
    const auto baseDir = static_cast<BidiUtils::BidiBaseDir>(
        BidiUtils::detectParagraphLevel(wordText, block.getBlockStyle().isRtl ? 1 : 0));
    if (!FocusReadingText::drawSplitRuns(wordText, wordLength, focusBoundary, fullWordX,
                                         block.focusRunOffset(wordIndex), textStyle,
                                         baseDir == BidiUtils::BidiBaseDir::RTL,
                                         [&](const int runX, const char* runText, const EpdFontFamily::Style runStyle) {
                                           renderer.drawText(lineFontId, runX, textY, runText, true, runStyle, baseDir);
                                         })) {
      renderer.drawText(lineFontId, wordX, textY, visibleText, true, textStyle);
    }
    if (clipped) renderer.endTextClip();
    return true;
  });
}

bool EpubReaderActivity::inkKeptPageEarly(GfxRenderer& renderer, const std::string& bookPath) {
  earlyInkHash.store(0);
  const char* skip = nullptr;
  if (keptPage.key == 0 || !keptPage.bw || !keptStatus.valid || keptStatus.bookPath != bookPath) {
    skip = "no kept page";
  } else if (keptStatus.settingsSaves != CrossPointSettings::saveCount()) {
    skip = "settings saved since";
  } else if (APP_STATE.pendingBookmarkSpine != UINT16_MAX) {
    skip = "bookmark jump";
  } else if (!renderer.supportsAsyncRefresh()) {
    skip = "no deferred refresh";
  }
  if (skip) {
    LOG_DBG("ERS", "Early ink skipped: %s", skip);
    return false;
  }
  memcpy(renderer.getFrameBuffer(), keptPage.bw.get(), renderer.getBufferSize());
  if (keptStatus.bars) {
    // The framebuffer is physical: draw the bar as the reader would, then give Home's orientation back.
    const GfxRenderer::Orientation orientation = renderer.getOrientation();
    renderer.setOrientation(keptStatus.orientation);
    GUI.drawReaderStatusBar(renderer, ReaderStatusBarPosition::Top, keptStatus.content);
    GUI.drawReaderStatusBar(renderer, ReaderStatusBarPosition::Bottom, keptStatus.content);
    renderer.setOrientation(orientation);
  }
  earlyInkHash.store(frameHash(renderer));
  // The popup's path: the panel runs the waveform from a copy while the book loads.
  renderer.setDeferFastRefresh(true);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  renderer.setDeferFastRefresh(false);
  LOG_DBG("ERS", "Early ink: kept page of %s on the panel", bookPath.c_str());
  return true;
}

void EpubReaderActivity::renderStatusBar(const bool keep) const {
  if (keep) {
    keptStatus.filled = !statusBarVisible;
    keptStatus.bars = statusBarVisible;
    keptStatus.orientation = renderer.getOrientation();
    keptStatus.settingsSaves = CrossPointSettings::saveCount();
    keptStatus.bookPath = epub->getPath();
  }
  if (!statusBarVisible) {
    return;
  }

  const int estimatedPageCount = section->estimatedTotalPages();
  int currentPage = section->currentPage + 1;
  int pageCount = estimatedPageCount;
  const float bookProgress = activeFootnotePreview ? 0.0f : getCurrentBookProgressPercent();
  const float sectionProgress = (estimatedPageCount > 0)
                                    ? static_cast<float>(section->currentPage) / static_cast<float>(estimatedPageCount)
                                    : 0.0f;
  float chapterProgress = sectionProgress;
  bool pageCountEstimated = section->isBuilding() || section->isPartial();
  if (!activeFootnotePreview) {
    resolveChapterGroupPageProgress(currentPage, pageCount, chapterProgress, pageCountEstimated);
  }

  const auto topBar = SETTINGS.readerStatusBar(ReaderStatusBarPosition::Top);
  const auto bottomBar = SETTINGS.readerStatusBar(ReaderStatusBarPosition::Bottom);
  const auto uses = [&](const ReaderStatusBarItem item) { return topBar.contains(item) || bottomBar.contains(item); };

  uint32_t referencePage = 0;
  uint32_t referencePageCount = 0;
  if (activeFootnotePreview || !uses(ReaderStatusBarItem::StablePageNumber) ||
      !epub->resolveReferencePage(currentSpineIndex, sectionProgress, referencePage, referencePageCount)) {
    referencePage = 0;
    referencePageCount = 0;
  }

  std::string chapterTitle;
  char autoTurnLabel[96] = {};

  if (automaticPageTurnActive) {
    // Fixed-shape label on a per-page-render path: format on the stack instead of
    // allocating a std::to_string temporary and a concatenation result each time.
    // Sized for the longest translated prefix (Kazakh, 53 bytes) plus the interval
    // digits, so no locale is cut short or sliced mid-codepoint.
    snprintf(autoTurnLabel, sizeof(autoTurnLabel), "%s %lu", tr(STR_AUTO_TURN_ENABLED), pageTurnDuration / 1000);
  }

#if CROSSDINK_APP_CAP_TOUCH
  if (activeFootnotePreview) {
    // The touch header owns the preview title; keep the footer from repeating it.
  }
#else
  if (activeFootnotePreview && uses(ReaderStatusBarItem::TitleChapter)) {
    chapterTitle = tr(STR_FOOTNOTES);
  }
#endif
  else if (uses(ReaderStatusBarItem::TitleChapter)) {
    chapterTitle = tr(STR_UNNAMED);
    int titleSpineIndex = currentSpineIndex;
    int groupLastSpineIndex = currentSpineIndex;
    epub->resolveChapterGroupRange(currentSpineIndex, titleSpineIndex, groupLastSpineIndex);
    const int tocIndex = epub->getTocIndexForSpineIndex(titleSpineIndex);
    if (tocIndex != -1) {
      const auto tocItem = epub->getTocItem(tocIndex);
      chapterTitle = tocItem.title;
    } else if (!epub->getTitle().empty()) {
      // A cover or title page before the first TOC entry has no chapter: show the book.
      chapterTitle = epub->getTitle();
    }
  }

  const int bookmarkPageCount = estimatedPageCount > 0 ? estimatedPageCount : 1;
  const float rawProgress = (estimatedPageCount > 0)
                                ? (static_cast<float>(section->currentPage) / static_cast<float>(estimatedPageCount))
                                : 0.0f;
  const bool bookmarked =
      !activeFootnotePreview &&
      BOOKMARKS.hasBookmarkForPage(static_cast<uint16_t>(currentSpineIndex), rawProgress, bookmarkPageCount);
  char bookTime[24] = {};
  char chapterTime[24] = {};
  ReaderStatusBarContent content;
  content.bookProgress = bookProgress;
  content.chapterProgress = chapterProgress * 100.0f;
  content.chapterPage = currentPage;
  content.chapterPageCount = pageCount;
  content.stablePage = static_cast<int>(referencePage);
  content.stablePageCount = static_cast<int>(referencePageCount);
  const char* bookTitle = uses(ReaderStatusBarItem::TitleBook) ? epub->getTitle().c_str() : nullptr;
  if (activeFootnotePreview) {
#if CROSSDINK_APP_CAP_TOUCH
    bookTitle = nullptr;
#else
    bookTitle = tr(STR_FOOTNOTES);
#endif
  }
  content.bookTitle = bookTitle;
  content.chapterTitle = chapterTitle.c_str();
  content.timeLeftBook = !activeFootnotePreview && uses(ReaderStatusBarItem::TimeLeftBook) &&
                                 formatTimeLeftLabel(bookTime, sizeof(bookTime), true)
                             ? bookTime
                             : nullptr;
  content.timeLeftChapter = !activeFootnotePreview && uses(ReaderStatusBarItem::TimeLeftChapter) &&
                                    formatTimeLeftLabel(chapterTime, sizeof(chapterTime), false)
                                ? chapterTime
                                : nullptr;
  content.bookmarked = bookmarked;
  content.showProgress = !activeFootnotePreview;
  content.pageCountEstimated = pageCountEstimated;
  content.darkMode = ReaderUtils::readerDarkModeEnabled();
  if (keep) {
    keptStatus.content = content;
    keptStatus.content.bookTitle = keptStatus.bookTitle;
    keptStatus.content.chapterTitle = keptStatus.chapterTitle;
    keptStatus.content.timeLeftBook = content.timeLeftBook ? keptStatus.timeLeftBook : nullptr;
    keptStatus.content.timeLeftChapter = content.timeLeftChapter ? keptStatus.timeLeftChapter : nullptr;
    keptStatus.filled =
        keepStatusText(renderer, content.bookTitle, keptStatus.bookTitle, sizeof(keptStatus.bookTitle)) &&
        keepStatusText(renderer, content.chapterTitle, keptStatus.chapterTitle, sizeof(keptStatus.chapterTitle)) &&
        keepStatusText(renderer, content.timeLeftBook, keptStatus.timeLeftBook, sizeof(keptStatus.timeLeftBook)) &&
        keepStatusText(renderer, content.timeLeftChapter, keptStatus.timeLeftChapter,
                       sizeof(keptStatus.timeLeftChapter));
    if (!content.bookTitle) keptStatus.content.bookTitle = nullptr;
  }
  GUI.drawReaderStatusBar(renderer, ReaderStatusBarPosition::Top, content);
  if (automaticPageTurnActive) {
    // Replace titles only after the configured top bar has been drawn.
    content.bookTitle = autoTurnLabel;
    content.chapterTitle = autoTurnLabel;
    content.autoTurnLabel = autoTurnLabel;
  }
  GUI.drawReaderStatusBar(renderer, ReaderStatusBarPosition::Bottom, content);
}

void EpubReaderActivity::refreshChapterGroupEstimate(const uint16_t viewportWidth, const uint16_t viewportHeight) {
  if (!epub || !section) {
    chapterGroupEstimate = {};
    return;
  }

  int firstSpineIndex = currentSpineIndex;
  int lastSpineIndex = currentSpineIndex;
  if (!epub->resolveChapterGroupRange(currentSpineIndex, firstSpineIndex, lastSpineIndex) ||
      firstSpineIndex == lastSpineIndex) {
    chapterGroupEstimate = {};
    return;
  }

  uint32_t signature = 2166136261U;
  const auto mix = [&signature](const uint32_t value) {
    signature ^= value;
    signature *= 16777619U;
  };
  mix(static_cast<uint32_t>(activeSectionFontId != 0 ? activeSectionFontId : SETTINGS.getReaderFontId()));
  mix(viewportWidth);
  mix(viewportHeight);
  mix(static_cast<uint32_t>(SETTINGS.getReaderLineCompression() * 1000.0f));
  mix(SETTINGS.extraParagraphSpacing);
  mix(SETTINGS.forceParagraphIndents);
  mix(SETTINGS.paragraphAlignment);
  mix(SETTINGS.hyphenationEnabled);
  mix(SETTINGS.embeddedStyle);
  mix(SETTINGS.imageLayoutMode());
  mix(SETTINGS.publisherFonts);
  mix(SETTINGS.focusReadingEnabled);
  mix(SETTINGS.guideReadingEnabled);
  mix(SETTINGS.wordSpacing);
  mix(SETTINGS.characterSpacing);
  mix(SETTINGS.epubRenderMode);
  if (chapterGroupEstimate.valid && chapterGroupEstimate.currentSpineIndex == currentSpineIndex &&
      chapterGroupEstimate.settingsSignature == signature) {
    return;
  }

  ChapterGroupEstimateCache refreshed;
  refreshed.currentSpineIndex = currentSpineIndex;
  refreshed.firstSpineIndex = firstSpineIndex;
  refreshed.lastSpineIndex = lastSpineIndex;
  refreshed.settingsSignature = signature;
  const int readerFontId = activeSectionFontId != 0 ? activeSectionFontId : SETTINGS.getReaderFontId();
  const EpubRenderMode renderMode = normalizeRenderMode(SETTINGS.epubRenderMode);

  for (int spineIndex = firstSpineIndex; spineIndex <= lastSpineIndex; ++spineIndex) {
    if (spineIndex == currentSpineIndex) continue;
    const size_t previousCumulative = spineIndex > 0 ? epub->getCumulativeSpineItemSize(spineIndex - 1) : 0;
    const size_t cumulative = epub->getCumulativeSpineItemSize(spineIndex);
    const uint32_t spineBytes =
        cumulative > previousCumulative
            ? static_cast<uint32_t>(std::min<size_t>(cumulative - previousCumulative, UINT32_MAX))
            : 0;

    Section sibling(epub, spineIndex, renderer, sectionCacheSuffixForRenderMode(renderMode));
    const bool loaded = sibling.loadSectionFile(
        readerRenderSpecForProfile(readerFontId, viewportWidth, viewportHeight, buildProfileForRenderMode(renderMode)));
    const uint64_t siblingImageUnits = loaded ? sibling.estimatedProtectedImageUnits() : 0;
    const uint64_t siblingNonImageUnits = loaded ? sibling.estimatedNonImageProjectionUnits() : 0;
    if ((siblingImageUnits > 0 || siblingNonImageUnits > 0) && spineBytes > 0) {
      refreshed.knownSiblingImageUnits += siblingImageUnits;
      refreshed.knownSiblingNonImageUnits += siblingNonImageUnits;
      refreshed.knownSiblingBytes += spineBytes;
      refreshed.siblingEstimateUsed = refreshed.siblingEstimateUsed || sibling.isPartial() || sibling.isBuilding();
      if (spineIndex < currentSpineIndex) {
        refreshed.precedingKnownImageUnits += siblingImageUnits;
        refreshed.precedingKnownNonImageUnits += siblingNonImageUnits;
      }
    } else {
      refreshed.unknownSiblingBytes += spineBytes;
      refreshed.unknownSiblingCount++;
      if (spineIndex < currentSpineIndex) {
        refreshed.precedingUnknownBytes += spineBytes;
        refreshed.precedingUnknownCount++;
      }
    }
  }
  refreshed.valid = true;
  chapterGroupEstimate = refreshed;
  LOG_DBG(
      "ERS",
      "Chapter group estimate: spine=%d range=%d-%d known=%llu image/%llu text units/%lu bytes unknown=%u/%lu bytes",
      currentSpineIndex, firstSpineIndex, lastSpineIndex,
      static_cast<unsigned long long>(refreshed.knownSiblingImageUnits),
      static_cast<unsigned long long>(refreshed.knownSiblingNonImageUnits),
      static_cast<unsigned long>(refreshed.knownSiblingBytes), refreshed.unknownSiblingCount,
      static_cast<unsigned long>(refreshed.unknownSiblingBytes));
}

bool EpubReaderActivity::resolveChapterGroupPageProgress(int& currentPage, int& pageCount, float& chapterProgress,
                                                         bool& pageCountEstimated) const {
  if (!chapterGroupEstimate.valid || !section || chapterGroupEstimate.currentSpineIndex != currentSpineIndex) {
    return false;
  }
  const size_t previousCumulative = currentSpineIndex > 0 ? epub->getCumulativeSpineItemSize(currentSpineIndex - 1) : 0;
  const size_t cumulative = epub->getCumulativeSpineItemSize(currentSpineIndex);
  const uint32_t currentBytes =
      cumulative > previousCumulative
          ? static_cast<uint32_t>(std::min<size_t>(cumulative - previousCumulative, UINT32_MAX))
          : 0;
  const uint64_t currentImageUnits = section->estimatedProtectedImageUnits();
  const uint64_t currentNonImageUnits = section->estimatedNonImageProjectionUnits();
  const uint64_t knownImageUnits = chapterGroupEstimate.knownSiblingImageUnits + currentImageUnits;
  const uint64_t knownNonImageUnits = chapterGroupEstimate.knownSiblingNonImageUnits + currentNonImageUnits;
  const uint64_t knownBytes = static_cast<uint64_t>(chapterGroupEstimate.knownSiblingBytes) + currentBytes;
  if (knownImageUnits + knownNonImageUnits == 0 || knownBytes == 0) return false;

  const auto estimateUnknownUnits = [knownNonImageUnits, knownBytes](const uint32_t bytes, const uint16_t itemCount) {
    if (bytes == 0 || itemCount == 0) return uint64_t{0};
    const uint64_t projected = PageCountEstimator::projectNonImageUnits(knownNonImageUnits, bytes, knownBytes);
    const uint64_t minimum = static_cast<uint64_t>(itemCount) * PageCountEstimator::kUnitsPerPage;
    return std::max(minimum, projected);
  };
  const uint64_t unknownUnits =
      estimateUnknownUnits(chapterGroupEstimate.unknownSiblingBytes, chapterGroupEstimate.unknownSiblingCount);
  const uint64_t precedingUnknownUnits =
      estimateUnknownUnits(chapterGroupEstimate.precedingUnknownBytes, chapterGroupEstimate.precedingUnknownCount);
  const uint64_t groupedTotalUnits = knownImageUnits + knownNonImageUnits + unknownUnits;
  const uint64_t groupedCurrentUnits =
      chapterGroupEstimate.precedingKnownImageUnits + chapterGroupEstimate.precedingKnownNonImageUnits +
      precedingUnknownUnits + (static_cast<uint64_t>(section->currentPage) + 1U) * PageCountEstimator::kUnitsPerPage;
  const uint64_t groupedTotal = groupedTotalUnits / PageCountEstimator::kUnitsPerPage;
  const uint64_t groupedCurrent = groupedCurrentUnits / PageCountEstimator::kUnitsPerPage;
  pageCount = static_cast<int>(std::min<uint64_t>(PageCountEstimator::kMaxPages, std::max<uint64_t>(1, groupedTotal)));
  currentPage =
      static_cast<int>(std::min<uint64_t>(std::max<uint64_t>(1, groupedCurrent), static_cast<uint64_t>(pageCount)));
  chapterProgress = pageCount > 0 ? static_cast<float>(currentPage - 1) / static_cast<float>(pageCount) : 0.0f;
  pageCountEstimated = section->isBuilding() || section->isPartial() || chapterGroupEstimate.siblingEstimateUsed ||
                       chapterGroupEstimate.unknownSiblingCount > 0;
  return true;
}

bool EpubReaderActivity::isTocChapterDestination(const int targetSpineIndex, const std::string& anchor) const {
  if (!epub || targetSpineIndex < 0 || targetSpineIndex >= epub->getSpineItemsCount()) {
    return false;
  }

  const int firstTocIndex = epub->getTocIndexForSpineIndex(targetSpineIndex);
  if (firstTocIndex < 0) {
    return false;
  }

  // A file-level TOC target has no fragment. Otherwise require the matching
  // TOC anchor: a footnote may share a spine item with a chapter entry.
  if (anchor.empty()) {
    return true;
  }
  for (int tocIndex = firstTocIndex; tocIndex < epub->getTocItemsCount(); ++tocIndex) {
    const auto tocItem = epub->getTocItem(tocIndex);
    if (tocItem.spineIndex != targetSpineIndex) {
      break;
    }
    if (tocItem.anchor == anchor) {
      return true;
    }
  }
  return false;
}

std::string EpubReaderActivity::footnotePreviewCacheSuffix(const EpubRenderMode renderMode,
                                                           const std::string& anchor) const {
  const uint64_t anchorHash = hashFootnotePreviewAnchor(anchor);
  char previewSuffix[32];
  snprintf(previewSuffix, sizeof(previewSuffix), "_fn_%08lx%08lx", static_cast<unsigned long>(anchorHash >> 32),
           static_cast<unsigned long>(anchorHash & 0xffffffffULL));
  return std::string(sectionCacheSuffixForRenderMode(renderMode)) + previewSuffix;
}

void EpubReaderActivity::clearFootnotePreviewState() {
  pendingFootnotePreviewAnchor.clear();
  activeFootnotePreview = false;
}

void EpubReaderActivity::navigateToHref(const std::string& hrefStr, const bool savePosition,
                                        const bool preferFootnotePreview) {
  pageLoadRetryCount = 0;
  if (!epub) return;

  // Extract fragment anchor (e.g. "#note1" or "chapter2.xhtml#note1")
  std::string anchor;
  const auto hashPos = hrefStr.find('#');
  if (hashPos != std::string::npos && hashPos + 1 < hrefStr.size()) {
    anchor = hrefStr.substr(hashPos + 1);
  }

  // Check for same-file anchor reference (#anchor only)
  bool sameFile = !hrefStr.empty() && hrefStr[0] == '#';

  int targetSpineIndex;
  if (sameFile) {
    targetSpineIndex = currentSpineIndex;
  } else {
    targetSpineIndex = epub->resolveHrefToSpineIndex(hrefStr);
  }

  if (targetSpineIndex < 0) {
    LOG_DBG("ERS", "Could not resolve href: %s", hrefStr.c_str());
    return;
  }

  clearPendingManualPageTurns(true, "link");

  bool saveReturnPosition = savePosition;
  {
    RenderLock lock(*this);
    if (savePosition) {
      // Contents links can point at a place inside a chapter, including page-list
      // anchors that are absent from the chapter list. Check the source first.
      // The scan reads from SD and ZIP inflation can borrow the framebuffer.
      // Cached per chapter so footnote taps after the first skip the SD read.
      if (navDocSpine != currentSpineIndex) {
        GfxRenderer::FrameBufferLoan loan(renderer);
        bool sourceScanSucceeded = false;
        navDocIsContents = epub->isNavigationDocumentSpine(currentSpineIndex, &sourceScanSucceeded);
        if (sourceScanSucceeded) {
          navDocSpine = currentSpineIndex;
        } else {
          LOG_ERR("ERS", "Could not inspect contents source for link: %s", hrefStr.c_str());
        }
      }
      saveReturnPosition = !navDocIsContents;
    }
    if (saveReturnPosition) {
      EpubLinkReturnState::push(savedPositions, footnoteDepth,
                                {currentSpineIndex, section ? section->currentPage : nextPageNumber});
    }

    const bool useFootnotePreview = saveReturnPosition && !anchor.empty() &&
                                    (preferFootnotePreview || targetSpineIndex != currentSpineIndex) &&
                                    !isTocChapterDestination(targetSpineIndex, anchor);
    pendingAnchor = anchor;
    pendingFootnotePreviewAnchor = useFootnotePreview ? anchor : std::string{};
    activeFootnotePreview = false;
    currentSpineIndex = targetSpineIndex;
    nextPageNumber = 0;
    section.reset();
  }
  armReadingPaceWarmup(saveReturnPosition ? "href_navigation" : "chapter_link_navigation");
  requestUpdate();
}

void EpubReaderActivity::restoreSavedPosition() {
  pageLoadRetryCount = 0;
  if (footnoteDepth <= 0) return;
  clearPendingManualPageTurns(true, "restore");
  footnoteDepth--;
  const auto& pos = savedPositions[footnoteDepth];

  {
    RenderLock lock(*this);
    clearFootnotePreviewState();
    pendingAnchor.clear();
    currentSpineIndex = pos.spineIndex;
    nextPageNumber = pos.pageNumber;
    section.reset();
  }
  armReadingPaceWarmup("saved_position_restore");
  requestUpdate();
}
bool EpubReaderActivity::drawCurrentPageToBuffer(const std::string& filePath, GfxRenderer& renderer) {
  auto epub = makeUniqueNoThrow<Epub>(filePath, "/.crossdink");
  if (!epub) {
    LOG_ERR("SLP", "EPUB: failed to allocate book for sleep-page rendering");
    return false;
  }
  epub->setupCacheDir();

  ScopedReaderSettingsRestore restoreReaderSettings;
  const auto readerSettings = readBookReaderSettings(*epub);
  if (readerSettings.hasCustomReaderSettings) {
    applyReaderSettings(readerSettings.readerSettings);
  }
  if (readerSettings.hasSafeModeOverride) {
    applySafeModeReaderSettings();
  }
  SETTINGS.epubRenderMode = readerSettings.hasRenderModeOverride
                                ? normalizeRenderModeRaw(readerSettings.renderMode)
                                : static_cast<uint8_t>(EpubRenderMode::CrossDinkDefault);

  // Load CSS when embeddedStyle is enabled, as createSectionFile may need it to rebuild the cache.
  {
    GfxRenderer::FrameBufferLoan loan(renderer);
    if (!epub->load(true, SETTINGS.embeddedStyle == 0, Epub::XLocationLoadMode::Skip)) {
      LOG_DBG("SLP", "EPUB: failed to load %s", filePath.c_str());
      return false;
    }
    epub->ensureOptimizerImageIndex();
  }
  ensureReaderSdFontLoaded(renderer, epub.get());
#if CROSSDINK_SCALABLE_FONTS
  bookFontSystem.ensure(*epub, renderer, SETTINGS.publisherFontsEnabled(normalizeRenderMode(SETTINGS.epubRenderMode)));
  // Sleep reconstruction owns this temporary provider until its page and section are released.
  struct ScopedPublisherFonts {
    ~ScopedPublisherFonts() { bookFontSystem.close(); }
  } publisherFonts;
#endif

  // Load saved spine index and page number
  int spineIndex = 0, pageNumber = 0;
  EpubReaderUtils::Progress progress;
  if (EpubReaderUtils::loadProgress(*epub, progress, "SLP")) {
    spineIndex = progress.spineIndex;
    pageNumber = progress.pageNumber;
  }
  if (spineIndex < 0 || spineIndex >= epub->getSpineItemsCount()) spineIndex = 0;

  // Apply the reader orientation so margins match what the reader would produce
  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);

  const ReaderViewportLayout layout = computeReaderViewportLayout(renderer, /*automaticPageTurnActive=*/false);
  const uint16_t viewportWidth = layout.viewportWidth;
  const uint16_t viewportHeight = layout.viewportHeight;

  // Load or rebuild the section cache. Rebuilding is needed when the cache is missing or stale
  // (e.g. after a firmware update). A no-op popup callback avoids any UI during sleep preparation.
  const int readerFontId = SETTINGS.getReaderFontId();
  int renderFontId = readerFontId;
  const EpubRenderMode selectedRenderMode = normalizeRenderMode(SETTINGS.epubRenderMode);
  auto section =
      makeUniqueNoThrow<Section>(*epub, spineIndex, renderer, sectionCacheSuffixForRenderMode(selectedRenderMode));
  bool loadedSection = false;
  if (section) {
    loadedSection = section->loadSectionFile(readerRenderSpecForProfile(readerFontId, viewportWidth, viewportHeight,
                                                                        buildProfileForRenderMode(selectedRenderMode)));
  } else {
    LOG_ERR("SLP", "EPUB: failed to allocate section for spine %d", spineIndex);
  }

  bool sectionRebuilt = false;
  bool safeModeBuildSucceeded = false;
  EpubRenderMode usedRenderMode = selectedRenderMode;
  const auto rebuildSectionWithFallback = [&]() {
    bool layoutAbortedForLowMemory = false;
    auto buildWithFallback = [&](const SectionBuildProfile& profile) {
      layoutAbortedForLowMemory = false;
      section =
          makeUniqueNoThrow<Section>(*epub, spineIndex, renderer, sectionCacheSuffixForRenderMode(profile.renderMode));
      if (!section) {
        LOG_ERR("SLP", "EPUB: failed to allocate section builder for spine %d", spineIndex);
        return SectionBuildAttempt{false, true};
      }
      const bool succeeded = section->createSectionFile(
          readerRenderSpecForProfile(readerFontId, viewportWidth, viewportHeight, profile), []() {}, nullptr,
          &layoutAbortedForLowMemory);
      if (succeeded) usedRenderMode = profile.renderMode;
      return SectionBuildAttempt{succeeded, layoutAbortedForLowMemory};
    };
    auto beforeFallbackRetry = [&](const SectionBuildProfile& profile) {
      if (profile.safeMode) {
        LOG_DBG("SLP", "EPUB: retrying sleep-page rebuild with Safe Mode for spine %d", spineIndex);
        releaseReaderSdFontCachesForLowMemory(renderer, "SLP", "sleep-page safe mode rebuild");
      } else {
        LOG_DBG("SLP", "EPUB: retrying sleep-page rebuild with mode %u for spine %d",
                static_cast<unsigned>(profile.renderMode), spineIndex);
        releaseReaderSdFontCachesForLowMemory(renderer, "SLP", "sleep-page fallback rebuild");
      }
    };
    const SectionFallbackResult result = runSectionBuildFallbacks(selectedRenderMode, shouldAttemptSafeModeFallback(),
                                                                  buildWithFallback, beforeFallbackRetry);
    safeModeBuildSucceeded = result.usedSafeMode;
    return result.succeeded;
  };

  if (!loadedSection) {
    if (!MemoryBudget::hasHeapForOptionalEpubRebuild("SLP", "EPUB sleep-page cache rebuild", spineIndex)) {
      return false;
    }

    LOG_DBG("SLP", "EPUB: section cache not found for spine %d, rebuilding (free=%" PRIu32 ", maxAlloc=%" PRIu32 ")",
            spineIndex, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    if (!rebuildSectionWithFallback()) {
      LOG_ERR("SLP", "EPUB: failed to rebuild section cache for spine %d", spineIndex);
      return false;
    }
    sectionRebuilt = true;
  }

  if (pageNumber >= section->pageCount && loadedSection && section->isPartial()) {
    if (!MemoryBudget::hasHeapForOptionalEpubRebuild("SLP", "EPUB sleep-page partial catch-up", spineIndex)) {
      return false;
    }
    bool catchUpSucceeded = section->startBuild(readerRenderSpecForProfile(
        readerFontId, viewportWidth, viewportHeight, buildProfileForRenderMode(selectedRenderMode)));
    while (catchUpSucceeded && !section->isBuildComplete() && pageNumber >= section->pageCount) {
      catchUpSucceeded = section->buildSomeMore(BUILD_PAGES_PER_CHUNK);
    }
    if (!catchUpSucceeded) {
      if (!section->lastBuildLayoutAbortedForLowMemory()) return false;
      LOG_DBG("SLP", "EPUB: partial catch-up hit low heap; rebuilding with fallback modes");
      releaseReaderSdFontCachesForLowMemory(renderer, "SLP", "sleep-page partial fallback rebuild");
      section.reset();
      if (!rebuildSectionWithFallback()) return false;
      sectionRebuilt = true;
    }
  }
  if (sectionRebuilt) {
    if (safeModeBuildSucceeded) {
      applySafeModeReaderSettings();
      if (!saveSafeModeReaderSettingsForCache(epub->getCachePath())) {
        LOG_ERR("SLP", "EPUB: failed to save Safe Mode reader settings");
      }
    } else if (usedRenderMode != selectedRenderMode) {
      SETTINGS.epubRenderMode = static_cast<uint8_t>(usedRenderMode);
      saveBookRenderModeForCache(epub->getCachePath(), SETTINGS.epubRenderMode);
    }
    releaseReaderSdFontCachesForLowMemory(renderer, "SLP", "sleep-page section cache rebuild");
    LOG_DBG("SLP",
            "EPUB: section cache rebuilt for spine %d (pages=%u, font=%d, mode=%u free=%" PRIu32 ", maxAlloc=%" PRIu32
            ")",
            spineIndex, section->pageCount, renderFontId, static_cast<unsigned>(usedRenderMode), ESP.getFreeHeap(),
            ESP.getMaxAllocHeap());
  }
  if (pageNumber < 0 || pageNumber >= section->pageCount) return false;
  section->currentPage = pageNumber;

  auto page = section->loadPage(pageNumber);
  if (!page) {
    LOG_DBG("SLP", "EPUB: failed to load page %d", pageNumber);
    return false;
  }

  {
    GfxRenderer::FrameBufferLoan loan(renderer);
    ImageBlock::setExtractor(
        epub.get(),
        [](void* context, const char* source, const char* destination) {
          return static_cast<Epub*>(context)->extractItemToFile(source, destination, 256);
        },
        [](void* context, const char* source, int width, int height, const char* destination) {
          return static_cast<Epub*>(context)->seedOptimizerImageCache(source, width, height, destination);
        });
    page->prepareImageCaches();
    ImageBlock::setExtractor(nullptr, nullptr, nullptr);
  }
  renderer.clearScreen(ReaderUtils::readerBackgroundColor());
  page->render(renderer, renderFontId, layout.marginLeft, layout.marginTop, ReaderUtils::readerForegroundBlack());
  drawPublisherPageMarkers(renderer, *page, layout.marginTop, renderer.getScreenHeight() - layout.marginBottom,
                           ReaderUtils::readerForegroundBlack());
  // No displayBuffer call; caller (SleepActivity) handles that after compositing the overlay.
  return true;
}

void EpubReaderActivity::startDailyReadingInterval() {
  ReadingStatsDateTime local;
  if (pageShownAtMs != 0) getCurrentLocalDailyReadingDateTime(local);
  dailyReadingSession.start(local, SETTINGS.clockUtcOffsetQ);
  readingSessionDates.start(local, SETTINGS.clockUtcOffsetQ);
  readingSessionJournal.start(local, SETTINGS.clockUtcOffsetQ);
}

ScreenshotInfo EpubReaderActivity::getScreenshotInfo() const {
  ScreenshotInfo info;
  info.readerType = ScreenshotInfo::ReaderType::Epub;
  if (epub) {
    snprintf(info.title, sizeof(info.title), "%s", epub->getTitle().c_str());
    info.spineIndex = currentSpineIndex;
  }
  if (section) {
    const int totalPages = section->estimatedTotalPages();
    info.currentPage = section->currentPage + 1;
    info.totalPages = totalPages;
    if (epub && epub->getBookSize() > 0 && totalPages > 0) {
      const float chapterProgress = static_cast<float>(section->currentPage) / static_cast<float>(totalPages);
      int pct = static_cast<int>(epub->calculateProgress(currentSpineIndex, chapterProgress) * 100.0f + 0.5f);
      if (pct < 0) pct = 0;
      if (pct > 100) pct = 100;
      info.progressPercent = pct;
    }
  }
  return info;
}
