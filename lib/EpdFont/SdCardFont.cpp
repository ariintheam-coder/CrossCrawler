#include "SdCardFont.h"

#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <PoolBudget.h>
#include <UniqueCodepointSet.h>
#include <Utf8.h>

#include <algorithm>
#include <climits>
#include <cstring>
#include <memory>

#include "EpdFontFamily.h"

static_assert(sizeof(EpdGlyph) == 16, "EpdGlyph must be 16 bytes to match .cpfont file layout");
static_assert(sizeof(EpdUnicodeInterval) == 12, "EpdUnicodeInterval must be 12 bytes to match .cpfont file layout");
static_assert(sizeof(EpdKernClassEntry) == 3, "EpdKernClassEntry must be 3 bytes to match .cpfont file layout");
static_assert(sizeof(EpdLigaturePair) == 8, "EpdLigaturePair must be 8 bytes to match .cpfont file layout");

namespace {

// FNV-1a hash for content-based font ID generation
constexpr uint32_t FNV_OFFSET = 2166136261u;
constexpr uint32_t FNV_PRIME = 16777619u;

uint32_t fnv1a(const uint8_t* data, size_t len, uint32_t hash = FNV_OFFSET) {
  for (size_t i = 0; i < len; i++) {
    hash ^= data[i];
    hash *= FNV_PRIME;
  }
  return hash;
}

// .cpfont magic bytes
constexpr char CPFONT_MAGIC[8] = {'C', 'P', 'F', 'O', 'N', 'T', '\0', '\0'};
// CPFONT_VERSION is defined as a #define in SdCardFont.h so it can be
// stringified into FONT_MANIFEST_URL.
constexpr uint32_t HEADER_SIZE = 32;
constexpr uint32_t STYLE_TOC_ENTRY_SIZE = 32;
constexpr uint16_t CONTENT_BITMAP_BYTES = 4096;
constexpr uint32_t MAX_INTERVALS = 4096;
constexpr uint32_t MAX_GLYPHS = 65536;
constexpr uint32_t MAX_KERN_ENTRIES = 4096;

// Helper to read little-endian values from byte buffer
inline uint16_t readU16(const uint8_t* p) { return p[0] | (p[1] << 8); }
inline int16_t readI16(const uint8_t* p) { return static_cast<int16_t>(p[0] | (p[1] << 8)); }
inline uint32_t readU32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24); }

bool inspectContentGlyphs(HalFile& file, const uint32_t offset, const uint32_t count, uint16_t& bitmapBytes) {
  if (uint64_t(offset) + uint64_t(count) * sizeof(EpdGlyph) > file.fileSize() || !file.seekSet(offset)) {
    LOG_ERR("SDCF", "Cannot inspect content-size glyphs");
    return false;
  }
  // 128-byte batches keep SD reads small without one read per glyph.
  constexpr uint32_t BATCH_GLYPHS = 8;
  EpdGlyph glyphs[BATCH_GLYPHS];
  for (uint32_t i = 0; i < count;) {
    const uint32_t batch = std::min(count - i, BATCH_GLYPHS);
    const size_t bytes = batch * sizeof(EpdGlyph);
    if (file.read(glyphs, bytes) != static_cast<int>(bytes)) {
      LOG_ERR("SDCF", "Cannot read content-size glyphs");
      return false;
    }
    for (uint32_t j = 0; j < batch; ++j) {
      if (glyphs[j].dataLength > CONTENT_BITMAP_BYTES) {
        LOG_ERR("SDCF", "Content-size glyph exceeds scratch");
        return false;
      }
      bitmapBytes = std::max(bitmapBytes, glyphs[j].dataLength);
    }
    i += batch;
  }
  return true;
}

// Walks a null-terminated UTF-8 string and adds each codepoint to `codepoints`.
// Returns true if the set's capacity was reached (cap hit).
bool collectUniqueCodepoints(const char* text, UniqueCodepointSet& codepoints) {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(text);
  while (*p) {
    uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    if (utf8IsVariationSelector(cp)) continue;
    if (codepoints.add(cp)) return true;
  }
  return false;
}

uint32_t countUtf8Codepoints(const char* text, const uint32_t limit) {
  if (!text) return 0;
  const auto* p = reinterpret_cast<const unsigned char*>(text);
  uint32_t count = 0;
  while (*p && count < limit) {
    if (utf8NextCodepoint(&p) == 0) break;
    ++count;
  }
  return count;
}

const char* asCStr(const std::string& s) { return s.c_str(); }
const char* asCStr(const char* s) { return s; }

constexpr size_t MINI_RETAIN_MIN_FREE_HEAP = 40U * 1024U;
constexpr size_t MINI_RETAIN_MIN_MAX_ALLOC_HEAP = 32U * 1024U;
constexpr uint8_t MINI_UNDERUSE_RUNS_BEFORE_FREE = 3;

template <typename T, typename Capacity>
bool ensureArrayCapacity(T*& buffer, Capacity& capacity, const uint32_t needed) {
  if (buffer && capacity >= needed) return true;
  delete[] buffer;
  buffer = new (std::nothrow) T[needed > 0 ? needed : 1];
  capacity = buffer ? static_cast<Capacity>(needed) : 0;
  return buffer != nullptr;
}

}  // namespace

SdCardFont::~SdCardFont() { freeAll(); }

// --- Per-style free/cleanup ---

namespace {
HeapByteBuffer allocateMiniBitmap(const uint32_t needed, const bool preserveInternalReserve) {
  const size_t bytes = needed > 0 ? needed : 1;
  HeapByteBuffer bitmap;
  if (psramHeapAvailable()) {
    if (MemoryBudget::canAllocatePsram(bytes)) bitmap = makePsramByteBufferNoThrow(bytes);
    if (!bitmap && MemoryBudget::canAllocateInternal(bytes, MemoryBudget::EPUB_FONT_INTERNAL_RESERVE,
                                                     MINI_RETAIN_MIN_MAX_ALLOC_HEAP)) {
      bitmap = makeInternalByteBufferNoThrow(bytes);
    }
  } else if (!preserveInternalReserve ||
             (bytes <= ESP.getFreeHeap() && MemoryBudget::EPUB_FONT_INTERNAL_RESERVE <= ESP.getFreeHeap() - bytes &&
              bytes <= ESP.getMaxAllocHeap())) {
    bitmap = makeDefaultByteBufferNoThrow(bytes);
  }
  return bitmap;
}
}  // namespace

bool SdCardFont::ensureBitmapCapacity(PerStyle& s, const uint32_t needed) {
  if (s.miniBitmap && s.miniBitmapCapacity >= needed) return true;
  // Cold rebuilds release the old payload before growing. Incremental updates
  // allocate separately so a failed read/allocation can retain the resident view.
  s.miniData.bitmap = nullptr;
  s.miniBitmap.reset();
  s.miniBitmapCapacity = 0;
  s.miniBitmapUsed = 0;
  s.miniBitmapPool = MemoryPool::None;
  s.miniBitmap = allocateMiniBitmap(needed, false);
  if (!s.miniBitmap) return false;
  s.miniBitmapCapacity = needed;
  s.miniBitmapPool = byteBufferPool(s.miniBitmap.get());
  return true;
}

void SdCardFont::freeStyleMiniData(PerStyle& s) {
  delete[] s.miniIntervals;
  s.miniIntervals = nullptr;
  delete[] s.miniGlyphs;
  s.miniGlyphs = nullptr;
  s.miniBitmap.reset();
  s.miniBitmapPool = MemoryPool::None;
  s.miniIntervalCount = 0;
  s.miniGlyphCount = 0;
  s.miniIntervalCapacity = 0;
  s.miniGlyphCapacity = 0;
  s.miniBitmapCapacity = 0;
  s.miniBitmapUsed = 0;
  s.miniUnderuseRuns = 0;
  s.miniMetadataOnly = false;
  s.miniHysteresisPending = false;
  freeStyleMiniKern(s);
  memset(&s.miniData, 0, sizeof(s.miniData));
  s.epdFont.data = &s.stubData;
}

void SdCardFont::resetStyleMiniData(PerStyle& s) {
  if (ESP.getFreeHeap() < MINI_RETAIN_MIN_FREE_HEAP || ESP.getMaxAllocHeap() < MINI_RETAIN_MIN_MAX_ALLOC_HEAP) {
    freeStyleMiniData(s);
    return;
  }

  // Underuse hysteresis, on the bitmap arena (the dominant allocation): an
  // outlier page (e.g. three styles cramped together) would otherwise pin its
  // high-water arena for the rest of the book. Keep while the page used at
  // least 3/4 of capacity; release only after several consecutive rebuilds
  // below that, so alternating dense/sparse pages never thrash. Evaluated at
  // most once per rebuild (a scope both constructs and destructs through here,
  // and subset hits load nothing new to judge).
  if (s.miniHysteresisPending && s.miniBitmapCapacity > 0 && s.miniBitmapUsed > 0) {
    s.miniHysteresisPending = false;
    if (s.miniBitmapUsed < s.miniBitmapCapacity - s.miniBitmapCapacity / 4) {
      if (++s.miniUnderuseRuns >= MINI_UNDERUSE_RUNS_BEFORE_FREE) {
        LOG_DBG("SDCF", "Releasing underused mini buffers: used=%" PRIu32 " capacity=%" PRIu32, s.miniBitmapUsed,
                s.miniBitmapCapacity);
        freeStyleMiniData(s);
        return;
      }
    } else {
      s.miniUnderuseRuns = 0;
    }
  }
  // Data (intervals/glyphs/bitmaps/kern) deliberately survives the scope: the
  // next prewarm subset-checks against it, which is what lets the idle prewarm
  // of page N+1 serve the actual page turn with zero SD reads.
}

void SdCardFont::freeStyleLigatures(PerStyle& s) {
  s.stubData.ligaturePairs = nullptr;
  s.stubData.ligaturePairCount = 0;
  s.miniData.ligaturePairs = nullptr;
  s.miniData.ligaturePairCount = 0;
  delete[] s.ligaturePairs;
  s.ligaturePairs = nullptr;
  s.ligaturesLoaded = false;
}

void SdCardFont::freeStyleMiniKern(PerStyle& s) {
  delete[] s.miniKernLeftClasses;
  s.miniKernLeftClasses = nullptr;
  delete[] s.miniKernRightClasses;
  s.miniKernRightClasses = nullptr;
  delete[] s.miniKernMatrix;
  s.miniKernMatrix = nullptr;
  s.miniKernLeftEntryCount = 0;
  s.miniKernRightEntryCount = 0;
  s.miniKernLeftClassCount = 0;
  s.miniKernRightClassCount = 0;
  s.miniKernLeftCapacity = 0;
  s.miniKernRightCapacity = 0;
  s.miniKernMatrixCapacity = 0;
  s.miniKernBuilt = false;
  // The visible view must never borrow freed mini buffers on a failed top-up.
  applyKernLigaturePointers(s, s.miniData, false);
}

void SdCardFont::freeStyleAll(PerStyle& s) {
  freeStyleMiniData(s);
  // A shared table is owned by the style it was aliased from -- that style's own
  // freeStyleAll() call frees it. Deleting it here too would double-free.
  if (!s.intervalsShared) {
    delete[] s.fullIntervals;
    delete[] s.bmpIntervals;
  }
  s.fullIntervals = nullptr;
  s.bmpIntervals = nullptr;
  s.intervalsShared = false;
  s.bmpIntervalCount = 0;
  freeStyleLigatures(s);
  freeStyleKernClasses(s);
  s.present = false;
}

// --- Global free/cleanup ---

void SdCardFont::freeAll() {
  clearOverflow();
  clearPersistentCache();
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    freeStyleAll(styles_[i]);
  }
  styleCount_ = 0;
  contentHash_ = 0;
  loaded_ = false;
  contentBitmap_.reset();
  contentMetrics_.reset();
  contentBitmapBytes_ = 0;
  leanContent_ = false;
}

void SdCardFont::clearOverflow() {
  for (uint32_t i = 0; i < overflowCount_; i++) {
    if (!leanContent_) delete[] overflow_[i].bitmap;
    overflow_[i].bitmap = nullptr;
    overflow_[i].codepoint = 0;
  }
  overflowCount_ = 0;
  overflowNext_ = 0;
}

// --- Per-style kern/ligature ---

void SdCardFont::applyKernLigaturePointers(PerStyle& s, EpdFontData& data, const bool includeKerning) const {
  // Kern data uses the per-page mini tables (renumbered class IDs). The full
  // kern matrix is never resident — see PerStyle::miniKernMatrix comment.
  data.kernLeftClasses = includeKerning ? s.miniKernLeftClasses : nullptr;
  data.kernRightClasses = includeKerning ? s.miniKernRightClasses : nullptr;
  // .cpfont files map packed class tables and a dense matrix. Explicitly clear
  // the built-in-only representation because getKerning() selects by pointer.
  data.kernLeftCodepoints = nullptr;
  data.kernLeftClassIds = nullptr;
  data.kernRightCodepoints = nullptr;
  data.kernRightClassIds = nullptr;
  data.kernMatrix = includeKerning ? s.miniKernMatrix : nullptr;
  data.kernRowOffsets = nullptr;
  data.kernSparseCols = nullptr;
  data.kernSparseValues = nullptr;
  data.kernLeftEntryCount = includeKerning ? s.miniKernLeftEntryCount : 0;
  data.kernRightEntryCount = includeKerning ? s.miniKernRightEntryCount : 0;
  data.kernLeftClassCount = includeKerning ? s.miniKernLeftClassCount : 0;
  data.kernRightClassCount = includeKerning ? s.miniKernRightClassCount : 0;
  // Ligatures are small (typically < 1KB) so they stay resident.
  data.ligaturePairs = s.ligaturePairs;
  data.ligaturePairCount = s.ligaturePairs ? s.header.ligaturePairCount : 0;
}

bool SdCardFont::loadStyleLigatures(PerStyle& s) {
  if (s.ligaturesLoaded) return true;
  if (s.header.ligaturePairCount == 0) {
    s.ligaturesLoaded = true;
    return true;
  }

  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont for ligatures: %s", filePath_);
    return false;
  }
  s.ligaturePairs = makeUniqueNoThrow<EpdLigaturePair[]>(s.header.ligaturePairCount).release();
  if (!s.ligaturePairs) {
    LOG_ERR("SDCF", "Failed to allocate ligature pairs");
    return false;
  }
  if (!file.seekSet(s.ligatureFileOffset)) {
    LOG_ERR("SDCF", "Failed to seek to ligature data");
    freeStyleLigatures(s);
    return false;
  }
  size_t sz = s.header.ligaturePairCount * sizeof(EpdLigaturePair);
  if (file.read(reinterpret_cast<uint8_t*>(s.ligaturePairs), sz) != static_cast<int>(sz)) {
    LOG_ERR("SDCF", "Failed to read ligature pairs");
    freeStyleLigatures(s);
    return false;
  }

  s.ligaturesLoaded = true;

  // Make ligatures visible to the stub (used when no mini data built yet).
  // Kern stays nullptr on the stub — it is only wired in miniData via
  // applyKernLigaturePointers() after buildMiniKernMatrix() runs.
  s.stubData.ligaturePairs = s.ligaturePairs;
  s.stubData.ligaturePairCount = s.header.ligaturePairCount;

  LOG_DBG("SDCF", "Ligatures loaded: %u", s.header.ligaturePairCount);
  return true;
}

// --- Per-page mini kern matrix ---

void SdCardFont::freeStyleKernClasses(PerStyle& s) {
  delete[] s.kernLeftClasses;
  s.kernLeftClasses = nullptr;
  delete[] s.kernRightClasses;
  s.kernRightClasses = nullptr;
  s.kernClassesLoaded = false;
}

// Loads the codepoint->class tables once per style (~3KB each, PSRAM on S3).
// They stay resident so a page's mini kern build reads only matrix rows.
bool SdCardFont::loadStyleKernClasses(PerStyle& s) {
  if (s.kernClassesLoaded) return true;
  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont for kern classes: %s", filePath_);
    return false;
  }
  s.kernLeftClasses = makeUniqueNoThrow<EpdKernClassEntry[]>(s.header.kernLeftEntryCount).release();
  s.kernRightClasses = makeUniqueNoThrow<EpdKernClassEntry[]>(s.header.kernRightEntryCount).release();
  if (!s.kernLeftClasses || !s.kernRightClasses) {
    LOG_ERR("SDCF", "Failed to allocate kern classes (%u+%u bytes)", s.header.kernLeftEntryCount * 3u,
            s.header.kernRightEntryCount * 3u);
    freeStyleKernClasses(s);
    return false;
  }
  const int leftSz = s.header.kernLeftEntryCount * sizeof(EpdKernClassEntry);
  const int rightSz = s.header.kernRightEntryCount * sizeof(EpdKernClassEntry);
  if (!file.seekSet(s.kernLeftFileOffset) ||
      file.read(reinterpret_cast<uint8_t*>(s.kernLeftClasses), leftSz) != leftSz ||
      !file.seekSet(s.kernRightFileOffset) ||
      file.read(reinterpret_cast<uint8_t*>(s.kernRightClasses), rightSz) != rightSz) {
    LOG_ERR("SDCF", "Failed to read kern classes");
    freeStyleKernClasses(s);
    return false;
  }
  s.kernClassesLoaded = true;
  return true;
}

// Local copy of EpdFont.cpp's lookupKernClass (that one is file-static there).
// Returns the 1-based class ID for `cp`, or 0 if the codepoint has no kerning class.
static uint8_t miniLookupKernClass(const EpdKernClassEntry* entries, uint16_t count, uint8_t classCount, uint32_t cp) {
  if (!entries || count == 0 || cp > 0xFFFF) return 0;
  const auto target = static_cast<uint16_t>(cp);
  const auto* end = entries + count;
  const auto it =
      std::lower_bound(entries, end, target, [](const EpdKernClassEntry& e, uint16_t v) { return e.codepoint < v; });
  // An ID past the matrix would index outside it; treat the entry as unkerned.
  return (it != end && it->codepoint == target && it->classId <= classCount) ? it->classId : 0;
}

// Build a small per-page kern matrix containing ONLY the (leftClass, rightClass)
// pairs reachable from codepoints in the current text. Class IDs are renumbered
// to a dense 1..N range so the resulting matrix is usedLeft × usedRight (typical
// Latin page: ~25×25 bytes) instead of the font's full ~180×200 (~36KB).
//
// Correctness: EpdFont::getKerning only touches `kernLeftClasses` /
// `kernRightClasses` / `kernMatrix` / the count fields — we swap all of them to
// the mini versions together in applyKernLigaturePointers, so a codepoint not
// on this page simply returns class 0 (no kerning), which was the pre-existing
// behavior for any codepoint outside the kern classes.
bool SdCardFont::buildMiniKernMatrix(PerStyle& s, const uint32_t* codepoints, uint32_t cpCount) {
  // No freeStyleMiniKern here: it zeroed the capacities, which forced the
  // ensureArrayCapacity calls below to reallocate every page and defeated the
  // buffer reuse. prewarmStyle is the only caller and the success path
  // overwrites the contents and all four counts, so keeping the buffers is
  // safe. The early returns zero the counts (buffers kept) so a page with no
  // applicable kern pairs kerns as none instead of through the previous
  // page's tables.
  const auto resetMiniKernCounts = [&s]() {
    s.miniKernLeftEntryCount = 0;
    s.miniKernRightEntryCount = 0;
    s.miniKernLeftClassCount = 0;
    s.miniKernRightClassCount = 0;
  };
  if (s.header.kernLeftEntryCount == 0 || s.header.kernRightEntryCount == 0 || cpCount == 0) {
    resetMiniKernCounts();
    return true;  // font has no kern classes — nothing to build
  }

  // Its own open closes before the matrix read below opens the file again.
  if (!loadStyleKernClasses(s)) {
    freeStyleMiniKern(s);
    return false;
  }

  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont for mini kern: %s", filePath_);
    freeStyleMiniKern(s);
    return false;
  }

  // Scratch: left and right class per page codepoint, then one matrix row.
  // Freed on return.
  auto scratch = makeUniqueNoThrow<uint8_t[]>(cpCount * 2 + s.header.kernRightClassCount);
  if (!scratch) {
    LOG_ERR("SDCF", "Failed to allocate mini kern scratch (%" PRIu32 " bytes)",
            cpCount * 2 + s.header.kernRightClassCount);
    freeStyleMiniKern(s);
    return false;
  }
  uint8_t* leftClasses = scratch.get();
  uint8_t* rightClasses = leftClasses + cpCount;
  uint8_t* io = rightClasses + cpCount;
  for (uint32_t i = 0; i < cpCount; i++) {
    leftClasses[i] =
        miniLookupKernClass(s.kernLeftClasses, s.header.kernLeftEntryCount, s.header.kernLeftClassCount, codepoints[i]);
    rightClasses[i] = miniLookupKernClass(s.kernRightClasses, s.header.kernRightEntryCount,
                                          s.header.kernRightClassCount, codepoints[i]);
  }

  // Step 1: mark used left/right classes and count the page's kerned codepoints.
  bool usedLeft[256] = {};
  bool usedRight[256] = {};
  uint16_t miniLeftCount = 0;
  uint16_t miniRightCount = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    if (leftClasses[i]) {
      usedLeft[leftClasses[i]] = true;
      miniLeftCount++;
    }
    if (rightClasses[i]) {
      usedRight[rightClasses[i]] = true;
      miniRightCount++;
    }
  }

  // Step 2: build renumber maps (oldClassId -> newClassId, 1-based) and
  // reverse maps (newClassId -> oldClassId) for the SD read step.
  uint8_t leftRenumber[256] = {};
  uint8_t rightRenumber[256] = {};
  uint8_t newToOldLeft[256] = {};
  uint8_t newToOldRight[256] = {};
  uint16_t numLeft = 0, numRight = 0;  // up to 255: a uint8_t loop counter would never end
  for (int i = 1; i < 256; i++) {
    if (usedLeft[i]) {
      numLeft++;
      leftRenumber[i] = static_cast<uint8_t>(numLeft);
      newToOldLeft[numLeft] = static_cast<uint8_t>(i);
    }
    if (usedRight[i]) {
      numRight++;
      rightRenumber[i] = static_cast<uint8_t>(numRight);
      newToOldRight[numRight] = static_cast<uint8_t>(i);
    }
  }
  if (numLeft == 0 || numRight == 0) {
    resetMiniKernCounts();
    return true;  // no kern pairs applicable on this page
  }

  // Step 3: size the three mini buffers (reused across pages when they fit; the
  // per-page sizes vary by a few entries, which as free+realloc churn was punching
  // non-coalescing holes in the heap every page turn).
  const uint32_t matrixBytes = static_cast<uint32_t>(numLeft) * numRight;
  if (!ensureArrayCapacity(s.miniKernLeftClasses, s.miniKernLeftCapacity, miniLeftCount) ||
      !ensureArrayCapacity(s.miniKernRightClasses, s.miniKernRightCapacity, miniRightCount) ||
      !ensureArrayCapacity(s.miniKernMatrix, s.miniKernMatrixCapacity, matrixBytes)) {
    LOG_ERR("SDCF", "Failed to allocate mini kern (%u+%u+%lu bytes)", miniLeftCount * 3u, miniRightCount * 3u,
            matrixBytes);
    freeStyleMiniKern(s);
    return false;
  }

  // Step 4: populate mini class tables. `codepoints` is already sorted (see
  // prewarm()) so the output is sorted by codepoint — required for binary
  // search in lookupKernClass during render.
  uint16_t lIdx = 0, rIdx = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    const auto cp = static_cast<uint16_t>(codepoints[i]);  // classes are only set for BMP codepoints
    if (leftClasses[i]) {
      s.miniKernLeftClasses[lIdx].codepoint = cp;
      s.miniKernLeftClasses[lIdx].classId = leftRenumber[leftClasses[i]];
      lIdx++;
    }
    if (rightClasses[i]) {
      s.miniKernRightClasses[rIdx].codepoint = cp;
      s.miniKernRightClasses[rIdx].classId = rightRenumber[rightClasses[i]];
      rIdx++;
    }
  }

  // Step 5: read the full matrix's rows for each used left class, keep only
  // columns for used right classes. One SD seek + one read per used left class;
  // a row is kernRightClassCount bytes (~200 for Literata).
  const auto* row = reinterpret_cast<const int8_t*>(io);
  for (uint16_t newL = 1; newL <= numLeft; newL++) {
    const uint8_t oldL = newToOldLeft[newL];
    const uint32_t rowFileOff = s.kernMatrixFileOffset + (oldL - 1u) * s.header.kernRightClassCount;
    if (!file.seekSet(rowFileOff)) {
      LOG_ERR("SDCF", "Failed to seek to kern row %u", oldL);
      freeStyleMiniKern(s);
      return false;
    }
    if (file.read(io, s.header.kernRightClassCount) != static_cast<int>(s.header.kernRightClassCount)) {
      LOG_ERR("SDCF", "Failed to read kern row %u", oldL);
      freeStyleMiniKern(s);
      return false;
    }
    int8_t* miniRow = s.miniKernMatrix + (newL - 1u) * numRight;
    for (uint16_t newR = 1; newR <= numRight; newR++) {
      miniRow[newR - 1] = row[newToOldRight[newR] - 1u];
    }
  }

  s.miniKernLeftEntryCount = lIdx;
  s.miniKernRightEntryCount = rIdx;
  s.miniKernLeftClassCount = static_cast<uint8_t>(numLeft);
  s.miniKernRightClassCount = static_cast<uint8_t>(numRight);

  LOG_DBG("SDCF", "Built mini kern: %u×%u matrix (%lu bytes, full was %u×%u = %lu bytes)", numLeft, numRight,
          matrixBytes, s.header.kernLeftClassCount, s.header.kernRightClassCount,
          static_cast<uint32_t>(s.header.kernLeftClassCount) * s.header.kernRightClassCount);
  return true;
}

// --- Glyph miss callback ---

void SdCardFont::applyGlyphMissCallback(uint8_t styleIdx) {
  overflowCtx_[styleIdx].self = this;
  overflowCtx_[styleIdx].styleIdx = styleIdx;

  auto& s = styles_[styleIdx];
  s.stubData.glyphMissHandler = &SdCardFont::onGlyphMiss;
  s.stubData.glyphMissCtx = &overflowCtx_[styleIdx];
  s.stubData.coverageHandler = &SdCardFont::onCoverageQuery;
}

bool SdCardFont::onCoverageQuery(void* ctx, const uint32_t codepoint) {
  const auto* octx = static_cast<OverflowContext*>(ctx);
  const PerStyle& s = octx->self->styles_[octx->styleIdx];
  if (!s.fullIntervals && !s.bmpIntervals) return false;  // coverage index freed/never loaded
  return octx->self->findGlobalGlyphIndex(s, codepoint) >= 0;
}

// --- Compute per-style file offsets from a base data offset ---

void SdCardFont::computeStyleFileOffsets(PerStyle& s, uint32_t baseOffset) {
  s.intervalsFileOffset = baseOffset;
  s.glyphsFileOffset = s.intervalsFileOffset + s.header.intervalCount * sizeof(EpdUnicodeInterval);
  s.kernLeftFileOffset = s.glyphsFileOffset + s.header.glyphCount * sizeof(EpdGlyph);
  s.kernRightFileOffset = s.kernLeftFileOffset + s.header.kernLeftEntryCount * sizeof(EpdKernClassEntry);
  s.kernMatrixFileOffset = s.kernRightFileOffset + s.header.kernRightEntryCount * sizeof(EpdKernClassEntry);
  s.ligatureFileOffset =
      s.kernMatrixFileOffset + static_cast<uint32_t>(s.header.kernLeftClassCount) * s.header.kernRightClassCount;
  s.bitmapFileOffset = s.ligatureFileOffset + s.header.ligaturePairCount * sizeof(EpdLigaturePair);
}

// --- Load ---

size_t SdCardFont::contentResidentBytes(const char* path, const size_t limit) {
  HalFile file;
  if (!Storage.openFileForRead("SDCF", path, file)) {
    LOG_ERR("SDCF", "Cannot inspect content font: %s", path);
    return 0;
  }
  // Only one small TOC/glyph record is held at a time. Close this handle
  // before the normal loader reopens the same path on hardware.
  const size_t bytes = [&]() -> size_t {
    uint8_t header[HEADER_SIZE];
    if (file.read(header, sizeof(header)) != sizeof(header) || memcmp(header, CPFONT_MAGIC, 8) != 0 ||
        readU16(header + 8) != CPFONT_VERSION || header[12] == 0 || header[12] > MAX_STYLES) {
      LOG_ERR("SDCF", "Invalid content-font header");
      return 0;
    }
    size_t resident = sizeof(SdCardFont) + CONTENT_METRICS_CACHE_BYTES;
    if (resident > limit) return 0;
    uint16_t bitmapBytes = 0;
    uint8_t styles = 0;
    for (uint8_t i = 0; i < header[12]; ++i) {
      uint8_t toc[STYLE_TOC_ENTRY_SIZE];
      if (!file.seekSet(HEADER_SIZE + i * STYLE_TOC_ENTRY_SIZE) || file.read(toc, sizeof(toc)) != sizeof(toc) ||
          toc[0] >= MAX_STYLES || (styles & (1U << toc[0]))) {
        LOG_ERR("SDCF", "Invalid content-font style TOC");
        return 0;
      }
      styles |= 1U << toc[0];
      const uint32_t intervals = readU32(toc + 4);
      const uint32_t glyphs = readU32(toc + 8);
      if (intervals > MAX_INTERVALS || glyphs > MAX_GLYPHS || readU16(toc + 17) > MAX_KERN_ENTRIES ||
          readU16(toc + 19) > MAX_KERN_ENTRIES) {
        LOG_ERR("SDCF", "Invalid content-font counts");
        return 0;
      }
      // Budget full-width, unshared tables: compact/shared tables can only
      // reduce actual residency. Kerning and page caches stay disabled.
      resident += size_t(intervals) * sizeof(EpdUnicodeInterval) + size_t(toc[23]) * sizeof(EpdLigaturePair);
      if (resident > limit) return 0;
      const uint64_t offset = uint64_t(readU32(toc + 24)) + uint64_t(intervals) * sizeof(EpdUnicodeInterval);
      if (offset > UINT32_MAX || !inspectContentGlyphs(file, static_cast<uint32_t>(offset), glyphs, bitmapBytes))
        return 0;
    }
    return bitmapBytes <= limit - resident ? resident + bitmapBytes : 0;
  }();
  file.close();
  return bytes;
}

bool SdCardFont::load(const char* path, const size_t residentLimit) {
  freeAll();
  leanContent_ = residentLimit != 0;
  size_t residentBytes = sizeof(SdCardFont);
  if (strlen(path) >= sizeof(filePath_)) {
    LOG_ERR("SDCF", "Path too long (%zu bytes, max %zu)", strlen(path), sizeof(filePath_) - 1);
    return false;
  }
  strncpy(filePath_, path, sizeof(filePath_) - 1);
  filePath_[sizeof(filePath_) - 1] = '\0';

  HalFile file;
  if (!Storage.openFileForRead("SDCF", path, file)) {
    LOG_ERR("SDCF", "Failed to open .cpfont: %s", path);
    return false;
  }

  fileSize_ = file.fileSize();
  corruptGlyphsLogged_ = 0;

  // Read and validate global header
  uint8_t headerBuf[HEADER_SIZE];
  if (file.read(headerBuf, HEADER_SIZE) != HEADER_SIZE) {
    LOG_ERR("SDCF", "Failed to read header");
    return false;
  }

  if (memcmp(headerBuf, CPFONT_MAGIC, 8) != 0) {
    LOG_ERR("SDCF", "Invalid magic bytes");
    return false;
  }

  uint16_t fileVersion = readU16(headerBuf + 8);
  if (fileVersion != CPFONT_VERSION) {
    LOG_ERR("SDCF", "Unsupported version: %u (expected %u)", fileVersion, CPFONT_VERSION);
    return false;
  }

  // Begin content hash: accumulate global header
  uint32_t hash = fnv1a(headerBuf, HEADER_SIZE);

  bool is2Bit = (readU16(headerBuf + 10) & 1) != 0;

  uint8_t styleCount = headerBuf[12];
  if (styleCount == 0 || styleCount > MAX_STYLES) {
    LOG_ERR("SDCF", "Invalid style count: %u", styleCount);
    return false;
  }

  // Read style TOC
  for (uint8_t i = 0; i < styleCount; i++) {
    uint8_t tocBuf[STYLE_TOC_ENTRY_SIZE];
    if (file.read(tocBuf, STYLE_TOC_ENTRY_SIZE) != STYLE_TOC_ENTRY_SIZE) {
      LOG_ERR("SDCF", "Failed to read style TOC entry %u", i);
      freeAll();
      return false;
    }

    // Accumulate TOC entry into content hash
    hash = fnv1a(tocBuf, STYLE_TOC_ENTRY_SIZE, hash);

    uint8_t styleId = tocBuf[0];
    if (styleId >= MAX_STYLES) {
      LOG_ERR("SDCF", "Invalid styleId %u in TOC", styleId);
      file.close();
      freeAll();
      return false;
    }

    auto& s = styles_[styleId];
    s.present = true;
    s.header.intervalCount = readU32(tocBuf + 4);
    s.header.glyphCount = readU32(tocBuf + 8);
    s.header.advanceY = tocBuf[12];
    s.header.ascender = readI16(tocBuf + 13);
    s.header.descender = readI16(tocBuf + 15);
    s.header.kernLeftEntryCount = readU16(tocBuf + 17);
    s.header.kernRightEntryCount = readU16(tocBuf + 19);
    s.header.kernLeftClassCount = tocBuf[21];
    s.header.kernRightClassCount = tocBuf[22];
    s.header.ligaturePairCount = tocBuf[23];
    s.header.is2Bit = is2Bit;

    // Sanity-check counts to reject malformed files before allocating.
    // Kern class counts are uint8 (bounded by type). Entry counts are uint16
    // but in practice a sane font has far fewer than 4096 per-side kern entries.
    if (s.header.intervalCount > MAX_INTERVALS || s.header.glyphCount > MAX_GLYPHS ||
        s.header.kernLeftEntryCount > MAX_KERN_ENTRIES || s.header.kernRightEntryCount > MAX_KERN_ENTRIES) {
      LOG_ERR("SDCF", "Style %u: unreasonable counts (iv=%" PRIu32 ", gl=%" PRIu32 ", kL=%u, kR=%u)", styleId,
              s.header.intervalCount, s.header.glyphCount, s.header.kernLeftEntryCount, s.header.kernRightEntryCount);
      file.close();
      freeAll();
      return false;
    }

    uint32_t dataOffset = readU32(tocBuf + 24);
    computeStyleFileOffsets(s, dataOffset);
  }

  // Optional font sizes must fit even when intervals cannot be shared. Reject
  // before allocating, rather than temporarily loading a large CJK table.
  if (leanContent_) {
    residentBytes += CONTENT_METRICS_CACHE_BYTES;
    if (residentBytes > residentLimit) {
      LOG_DBG("SDCF", "Content size exceeds %zu-byte resident budget", residentLimit);
      file.close();
      freeAll();
      return false;
    }
    for (const auto& s : styles_) {
      if (!s.present) continue;
      residentBytes += size_t(s.header.intervalCount) * sizeof(EpdUnicodeInterval) +
                       size_t(s.header.ligaturePairCount) * sizeof(EpdLigaturePair);
      if (residentBytes > residentLimit) {
        LOG_DBG("SDCF", "Content size exceeds %zu-byte resident budget", residentLimit);
        file.close();
        freeAll();
        return false;
      }
      if (!inspectContentGlyphs(file, s.glyphsFileOffset, s.header.glyphCount, contentBitmapBytes_)) {
        file.close();
        freeAll();
        return false;
      }
    }
    if (contentBitmapBytes_ > residentLimit - residentBytes) {
      LOG_DBG("SDCF", "Content size exceeds %zu-byte resident budget", residentLimit);
      file.close();
      freeAll();
      return false;
    }
    // Font-lifetime scratch (0..4KB) is reused for every glyph. Size it to
    // this file rather than reserving 4KB even for tiny glyphs.
    if (contentBitmapBytes_) contentBitmap_ = makeUniqueNoThrow<uint8_t[]>(contentBitmapBytes_);
    if (contentBitmapBytes_ && !contentBitmap_) {
      LOG_ERR("SDCF", "Cannot allocate content-size glyph scratch");
      file.close();
      freeAll();
      return false;
    }
    // Allocate once with the font: 3KB is too large for the reader task stack,
    // and each loaded size needs its own cache. Included in the resident ceiling.
    contentMetrics_ = makeUniqueNoThrow<ContentMetricsEntry[]>(CONTENT_METRICS_CACHE_SIZE);
    if (!contentMetrics_) {
      LOG_ERR("SDCF", "Cannot allocate content-size metrics cache (%zu bytes)", CONTENT_METRICS_CACHE_BYTES);
      file.close();
      freeAll();
      return false;
    }
  }
  styleCount_ = styleCount;
  contentHash_ = hash;

  // Load intervals into RAM for each present style. Records that fit in 16 bits
  // (BMP codepoints, glyph offset < 65536) form a compact 6-byte prefix and only
  // the rest keep the on-disk 12-byte form, so a mixed BMP + supplementary font
  // no longer pays full width for its whole table. Split-table idea adapted from
  // YACP (MIT): https://github.com/Sichroteph/YACP/commit/23568ad3580740068cd3466f400b6900f08a1a15
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    auto& s = styles_[i];
    if (!s.present) continue;

    if (!file.seekSet(s.intervalsFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek to intervals for style %u", i);
      freeAll();
      return false;
    }

    // Validate interval contents before any later code (findGlobalGlyphIndex,
    // glyph reads) trusts them. A malformed file could otherwise drive
    // out-of-range glyph indices into bogus on-disk reads.
    uint32_t bmpCount = 0;
    uint32_t expectedOffset = 0;
    uint32_t prevLast = 0;
    EpdUnicodeInterval iv{};

    // Regular/bold/italic weights of the same family almost always cover the identical codepoint
    // set, so a later style's table is usually a byte-for-byte copy of an earlier one's. Sharing
    // it saves a full table per style, which on a broad CJK font is tens of KB, and saves the
    // PEAK rather than just the residency: allocating first and de-duplicating afterwards still
    // needs both tables at once, and that peak is what fails on a tight heap.
    // The decision rides along with the validation read below -- every record is already being
    // read here -- so it costs no second pass over the table and no buffer to hold one.
    // A style stays a candidate only while its table has matched every record so far.
    uint8_t shareCandidates = 0;
    for (uint8_t k = 0; k < i; k++) {
      const auto& owner = styles_[k];
      if (!owner.present || owner.header.intervalCount != s.header.intervalCount) continue;
      if (!owner.bmpIntervals && !owner.fullIntervals) continue;
      shareCandidates |= static_cast<uint8_t>(1u << k);
    }
    for (uint32_t j = 0; j < s.header.intervalCount; ++j) {
      if (file.read(reinterpret_cast<uint8_t*>(&iv), sizeof(iv)) != sizeof(iv)) {
        LOG_ERR("SDCF", "Failed to read interval %" PRIu32 " for style %u", j, i);
        freeAll();
        return false;
      }
      if (iv.first > iv.last) {
        LOG_ERR("SDCF", "Style %u: invalid interval %" PRIu32 " (first 0x%lX > last 0x%lX)", i, j,
                static_cast<unsigned long>(iv.first), static_cast<unsigned long>(iv.last));
        file.close();
        freeAll();
        return false;
      }
      const uint32_t span = iv.last - iv.first + 1;
      const bool overlapsPrev = (j > 0 && iv.first <= prevLast);
      const bool spanTooBig = (span > s.header.glyphCount);
      const bool offsetMismatch = (iv.offset != expectedOffset);
      const bool offsetOverruns = (iv.offset > s.header.glyphCount - span);
      if (overlapsPrev || spanTooBig || offsetMismatch || offsetOverruns) {
        LOG_ERR("SDCF", "Style %u: invalid interval layout at %" PRIu32 " (overlap=%d span=%lu offMis=%d offOver=%d)",
                i, j, overlapsPrev, span, offsetMismatch, offsetOverruns);
        file.close();
        freeAll();
        return false;
      }
      // Compact records form a prefix; a range crossing U+FFFF belongs entirely to the full-width suffix.
      if (j == bmpCount && iv.last <= UINT16_MAX && iv.offset <= UINT16_MAX) ++bmpCount;
      for (uint8_t k = 0; k < i && shareCandidates != 0; k++) {
        if ((shareCandidates & (1u << k)) == 0) continue;
        const auto& owner = styles_[k];
        const auto candidate = owner.intervalAt(j);
        const bool same = candidate.first == iv.first && candidate.last == iv.last && candidate.offset == iv.offset;
        if (!same) shareCandidates &= static_cast<uint8_t>(~(1u << k));
      }
      expectedOffset += span;
      prevLast = iv.last;
    }

    // Survived every record: alias the earlier style's table instead of allocating a copy.
    // freeStyleAll() skips delete[] when intervalsShared is set, so only the owner frees.
    for (uint8_t k = 0; k < i && shareCandidates != 0; k++) {
      if ((shareCandidates & (1u << k)) == 0) continue;
      auto& owner = styles_[k];
      // Identical records give an identical BMP prefix length, so the split matches too.
      s.bmpIntervals = owner.bmpIntervals;
      s.fullIntervals = owner.fullIntervals;
      s.bmpIntervalCount = owner.bmpIntervalCount;
      s.intervalsShared = true;
      LOG_DBG("SDCF", "Style %u: sharing style %u's %" PRIu32 "-interval table (%" PRIu32 " B not allocated)", i, k,
              s.header.intervalCount,
              bmpCount * static_cast<uint32_t>(sizeof(PerStyle::BmpInterval16)) +
                  (s.header.intervalCount - bmpCount) * static_cast<uint32_t>(sizeof(EpdUnicodeInterval)));
      break;
    }

    // Only the allocate-and-read path below needs the records again; a shared style is done.
    if (!s.intervalsShared && !file.seekSet(s.intervalsFileOffset)) {
      LOG_ERR("SDCF", "Failed to seek back to intervals for style %u", i);
      freeAll();
      return false;
    }

    if (!s.intervalsShared) {
      s.bmpIntervalCount = static_cast<uint16_t>(bmpCount);  // <= MAX_INTERVALS (4096)
      const uint32_t fullCount = s.header.intervalCount - bmpCount;
      // Font-lifetime storage, up to 4096 * 12 bytes: too large for stack/static.
      // freeStyleAll() owns both allocations; shared styles borrow them without deleting.
      if (bmpCount > 0) {
        s.bmpIntervals = new (std::nothrow) PerStyle::BmpInterval16[bmpCount];
        if (!s.bmpIntervals) {
          LOG_ERR("SDCF", "Failed to allocate compact intervals for style %u", i);
          freeAll();
          return false;
        }
        for (uint32_t j = 0; j < bmpCount; ++j) {
          if (file.read(reinterpret_cast<uint8_t*>(&iv), sizeof(iv)) != sizeof(iv)) {
            LOG_ERR("SDCF", "Failed to read compact interval %" PRIu32 " for style %u", j, i);
            freeAll();
            return false;
          }
          s.bmpIntervals[j] = {static_cast<uint16_t>(iv.first), static_cast<uint16_t>(iv.last),
                               static_cast<uint16_t>(iv.offset)};
        }
      }
      if (fullCount > 0) {
        s.fullIntervals = new (std::nothrow) EpdUnicodeInterval[fullCount];
        if (!s.fullIntervals) {
          LOG_ERR("SDCF", "Failed to allocate %" PRIu32 " full intervals for style %u", fullCount, i);
          freeAll();
          return false;
        }
        const size_t intervalsBytes = fullCount * sizeof(EpdUnicodeInterval);
        if (file.read(reinterpret_cast<uint8_t*>(s.fullIntervals), intervalsBytes) !=
            static_cast<int>(intervalsBytes)) {
          LOG_ERR("SDCF", "Failed to read intervals for style %u", i);
          freeAll();
          return false;
        }
      }
      LOG_DBG(
          "SDCF", "Style %u interval RAM: compact=%" PRIu32 " full=%" PRIu32 " bytes=%u", i, bmpCount, fullCount,
          static_cast<unsigned>(bmpCount * sizeof(PerStyle::BmpInterval16) + fullCount * sizeof(EpdUnicodeInterval)));
    }

    // Initialize stub data
    memset(&s.stubData, 0, sizeof(s.stubData));
    s.stubData.advanceY = s.header.advanceY;
    s.stubData.ascender = s.header.ascender;
    s.stubData.descender = s.header.descender;
    s.stubData.is2Bit = s.header.is2Bit;

    s.epdFont.data = &s.stubData;
    applyGlyphMissCallback(i);
  }

  file.close();
  if (leanContent_) {
    for (auto& s : styles_) {
      if (s.present && !loadStyleLigatures(s)) {
        freeAll();
        return false;
      }
    }
  }
  loaded_ = true;

  LOG_DBG("SDCF", "Loaded: %s (v%u, %u styles)", path, CPFONT_VERSION, styleCount_);
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!styles_[i].present) continue;
    const auto& h = styles_[i].header;
  }
  return true;
}

// --- Codepoint lookup ---

int32_t SdCardFont::findGlobalGlyphIndex(const PerStyle& s, uint32_t codepoint) const {
  int left = 0;
  int right = static_cast<int>(s.header.intervalCount) - 1;
  while (left <= right) {
    int mid = left + (right - left) / 2;
    const auto iv = s.intervalAt(static_cast<uint32_t>(mid));
    if (codepoint < iv.first) {
      right = mid - 1;
    } else if (codepoint > iv.last) {
      left = mid + 1;
    } else {
      return static_cast<int32_t>(iv.offset + (codepoint - iv.first));
    }
  }
  return -1;
}

bool SdCardFont::readAdvance(uint32_t codepoint, uint8_t style, uint16_t* outAdvance) const {
  if (!outAdvance || !loaded_) return false;

  const uint8_t styleIdx = resolveStyle(style);
  if (styleIdx >= MAX_STYLES || !styles_[styleIdx].present) return false;
  const auto& s = styles_[styleIdx];
  if (advanceTableLookup(styleIdx, codepoint, outAdvance)) return true;
  if (!s.fullIntervals && !s.bmpIntervals) return false;

  int32_t glyphIndex = findGlobalGlyphIndex(s, codepoint);
  if (glyphIndex < 0 && codepoint != REPLACEMENT_GLYPH) {
    glyphIndex = findGlobalGlyphIndex(s, REPLACEMENT_GLYPH);
  }
  if (glyphIndex < 0) return false;

  if (contentMetrics_) {
    const auto* glyph = contentGlyphMetrics(codepoint, styleIdx, glyphIndex);
    if (!glyph) return false;
    *outAdvance = glyph->advanceX;
    return true;
  }

  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "readAdvance: failed to open .cpfont for U+%04" PRIX32 " style %u", codepoint, styleIdx);
    return false;
  }

  const uint32_t fileOff = s.glyphsFileOffset + static_cast<uint32_t>(glyphIndex) * sizeof(EpdGlyph);
  EpdGlyph glyph = {};
  if (!file.seekSet(fileOff) || file.read(reinterpret_cast<uint8_t*>(&glyph), sizeof(EpdGlyph)) != sizeof(EpdGlyph)) {
    LOG_ERR("SDCF", "readAdvance: failed to read glyph for U+%04" PRIX32 " style %u", codepoint, styleIdx);
    file.close();
    return false;
  }
  file.close();

  *outAdvance = glyphEntryValid(s, glyph, codepoint) ? glyph.advanceX : 0;
  return true;
}

const EpdGlyph* SdCardFont::contentGlyphMetrics(const uint32_t codepoint, const uint8_t styleIdx,
                                                const int32_t glyphIndex) const {
  // Mix Unicode and style into seven high hash bits (128 fixed slots).
  const uint32_t hash = (codepoint ^ (uint32_t(styleIdx) << 21)) * 2654435761U;
  auto& entry = contentMetrics_[hash >> 25];
  if (entry.codepoint == codepoint && entry.style == styleIdx) return &entry.glyph;
  HalFile file;
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Cannot open content font metrics");
    return nullptr;
  }
  EpdGlyph glyph{};
  const uint32_t offset = styles_[styleIdx].glyphsFileOffset + uint32_t(glyphIndex) * sizeof(EpdGlyph);
  const bool ok = file.seekSet(offset) && file.read(&glyph, sizeof(glyph)) == sizeof(glyph);
  file.close();
  if (!ok) {
    LOG_ERR("SDCF", "Cannot read content glyph metrics for U+%04" PRIX32 " style %u", codepoint, styleIdx);
    return nullptr;
  }
  if (!glyphEntryValid(styles_[styleIdx], glyph, codepoint)) glyph = EpdGlyph{};
  entry = {codepoint, glyph, styleIdx};
  return &entry.glyph;
}

// Adapted from CrossPoint #4091: reject damaged metadata before any bitmap read.
bool SdCardFont::glyphEntryValid(const PerStyle& s, const EpdGlyph& glyph, const uint32_t codepoint) const {
  const uint32_t pixels = static_cast<uint32_t>(glyph.width) * glyph.height;
  const uint32_t packed = s.header.is2Bit ? (pixels + 3) / 4 : (pixels + 7) / 8;
  const uint64_t end = static_cast<uint64_t>(s.bitmapFileOffset) + glyph.dataOffset + glyph.dataLength;
  if (glyph.dataLength == packed && end <= fileSize_) return true;
  if (corruptGlyphsLogged_ < 3) {
    ++corruptGlyphsLogged_;
    LOG_ERR("SDCF", "Corrupt glyph U+%04X in %s; drawing it as missing", static_cast<unsigned>(codepoint), filePath_);
  }
  return false;
}

// --- Prewarm ---

int SdCardFont::prewarm(const char* utf8Text, uint8_t styleMask, bool metadataOnly, const bool includeKerning) {
  lastPrewarmFailed_ = false;
  if (!loaded_) return failPrewarm(-1);
  styleMask = resolveStyleMask(styleMask);
  if (styleMask == 0) return 0;
  if (leanContent_) {
    for (uint8_t style = 0; style < MAX_STYLES; ++style) {
      if ((styleMask & (1 << style)) && !loadStyleLigatures(styles_[style])) return failPrewarm(-1);
    }
    return 0;  // Exact metrics stream from SD; bitmaps reuse the fixed scratch.
  }

  unsigned long startMs = millis();

  // Step 1: Extract unique codepoints from UTF-8 text (shared across all styles).
  // Dedup uses O(n^2) linear scan — worst case is MAX_PAGE_GLYPHS (512) unique codepoints
  // = ~131K comparisons, but in practice pages contain far fewer unique codepoints so the
  // actual cost is much lower. This is dwarfed by SD I/O that follows. Alternatives (hash
  // set, bitmap) exceed the 256-byte stack limit or add template bloat.
  // Heap-allocated: MAX_PAGE_GLYPHS * 4 = 2048 bytes, too large for stack (limit < 256 bytes)
  std::unique_ptr<uint32_t[]> codepoints(new (std::nothrow) uint32_t[MAX_PAGE_GLYPHS]);
  if (!codepoints) {
    LOG_ERR("SDCF", "Failed to allocate codepoint buffer (%u bytes)", MAX_PAGE_GLYPHS * 4);
    return failPrewarm(-1);
  }
  uint32_t cpCount = 0;

  const unsigned char* p = reinterpret_cast<const unsigned char*>(utf8Text);
  while (*p && cpCount < MAX_PAGE_GLYPHS) {
    uint32_t cp = utf8NextCodepoint(&p);
    if (cp == 0) break;
    if (utf8IsVariationSelector(cp)) continue;

    uint32_t* const sortedBegin = codepoints.get();
    uint32_t* const end = sortedBegin + cpCount;
    uint32_t* const position = std::lower_bound(sortedBegin, end, cp);
    if (position != end && *position == cp) continue;
    const size_t index = static_cast<size_t>(position - sortedBegin);
    memmove(position + 1, position, static_cast<size_t>(end - position) * sizeof(*position));
    codepoints[index] = cp;
    ++cpCount;
  }

  return prewarmCodepointSet(codepoints.get(), cpCount, styleMask, metadataOnly, includeKerning, startMs);
}

int SdCardFont::prewarmCodepoints(const uint32_t* sortedCodepoints, const uint32_t requestedCount, uint8_t styleMask,
                                  const bool metadataOnly, const bool includeKerning) {
  lastPrewarmFailed_ = false;
  if (!loaded_ || (requestedCount > 0 && !sortedCodepoints) || requestedCount > MAX_PAGE_GLYPHS) return failPrewarm(-1);
  styleMask = resolveStyleMask(styleMask);
  if (styleMask == 0) return 0;
  if (leanContent_) {
    for (uint8_t style = 0; style < MAX_STYLES; ++style) {
      if ((styleMask & (1 << style)) && !loadStyleLigatures(styles_[style])) return failPrewarm(-1);
    }
    return 0;
  }

  const unsigned long startMs = millis();
  const uint32_t emptyCodepoint = 0;
  const uint32_t* const codepointSpan = sortedCodepoints ? sortedCodepoints : &emptyCodepoint;
  // The common repeated-page case is already present in the resident mini.
  // Check that set before making the temporary 2 KiB expansion buffer. A hit
  // is allocation-free when the resident ligatures and requested kern matrix
  // are also ready.
  auto miniContains = [](const PerStyle& style, const uint32_t codepoint) {
    for (uint32_t i = 0; i < style.miniIntervalCount; ++i) {
      if (codepoint < style.miniIntervals[i].first) break;
      if (codepoint <= style.miniIntervals[i].last) return true;
    }
    return false;
  };
  auto miniCanServe = [&](const uint8_t styleIdx) {
    const PerStyle& style = styles_[styleIdx];
    if (!style.miniGlyphCount || style.miniIntervalCount == 0 || (style.miniMetadataOnly && !metadataOnly))
      return false;
    if (!metadataOnly && style.header.ligaturePairCount && !style.ligaturesLoaded) return false;
    if (!metadataOnly && includeKerning && !style.miniKernBuilt) return false;

    auto isCoveredOrMissing = [&](const uint32_t codepoint) {
      return miniContains(style, codepoint) || findGlobalGlyphIndex(style, codepoint) < 0;
    };
    for (uint32_t i = 0; i < requestedCount; ++i) {
      if (!isCoveredOrMissing(codepointSpan[i])) return false;
    }
    if (!isCoveredOrMissing(REPLACEMENT_GLYPH)) return false;

    if (!metadataOnly && style.ligaturePairs) {
      for (uint8_t i = 0; i < style.header.ligaturePairCount; ++i) {
        const uint32_t left = style.ligaturePairs[i].pair >> 16;
        const uint32_t right = style.ligaturePairs[i].pair & 0xFFFF;
        const bool hasLeft =
            left == REPLACEMENT_GLYPH || std::binary_search(codepointSpan, codepointSpan + requestedCount, left);
        const bool hasRight =
            right == REPLACEMENT_GLYPH || std::binary_search(codepointSpan, codepointSpan + requestedCount, right);
        const uint32_t output = style.ligaturePairs[i].ligatureCp;
        if (hasLeft && hasRight && !isCoveredOrMissing(output)) return false;
      }
    }
    return true;
  };

  bool miniHit = true;
  for (uint8_t style = 0; style < MAX_STYLES; ++style) {
    if ((styleMask & (1 << style)) && !miniCanServe(style)) {
      miniHit = false;
      break;
    }
  }
  if (miniHit) {
    int missed = 0;
    for (uint8_t style = 0; style < MAX_STYLES; ++style) {
      if (styleMask & (1 << style))
        missed += prewarmStyle(style, codepointSpan, requestedCount, metadataOnly, includeKerning);
    }
    stats_.prewarmTotalMs = millis() - startMs;
    return missed;
  }

  std::unique_ptr<uint32_t[]> codepoints(new (std::nothrow) uint32_t[MAX_PAGE_GLYPHS]);
  if (!codepoints) {
    LOG_ERR("SDCF", "Failed to allocate codepoint buffer (%u bytes)", MAX_PAGE_GLYPHS * 4);
    return failPrewarm(-1);
  }
  const uint32_t cpCount = requestedCount;
  if (cpCount) memcpy(codepoints.get(), codepointSpan, cpCount * sizeof(uint32_t));
  return prewarmCodepointSet(codepoints.get(), cpCount, styleMask, metadataOnly, includeKerning, startMs);
}

int SdCardFont::prewarmCodepointSet(uint32_t* codepoints, uint32_t cpCount, const uint8_t styleMask,
                                    const bool metadataOnly, const bool includeKerning, const unsigned long startMs) {
  // The span is sorted and unique. Insert any additions in-place so interval
  // merging below keeps its sorted-input contract without another sort pass.
  auto insertCodepoint = [&](const uint32_t cp) {
    uint32_t* const end = codepoints + cpCount;
    uint32_t* const position = std::lower_bound(codepoints, end, cp);
    if (position != end && *position == cp) return true;
    if (cpCount >= MAX_PAGE_GLYPHS) return false;
    const size_t index = static_cast<size_t>(position - codepoints);
    memmove(position + 1, position, static_cast<size_t>(end - position) * sizeof(*position));
    codepoints[index] = cp;
    ++cpCount;
    return true;
  };

  // Always include the replacement character
  insertCodepoint(REPLACEMENT_GLYPH);

  // Add ligature output codepoints from all styles being prewarmed.
  // Skip during metadata-only prewarm (layout measurement) to avoid loading
  // ligatures for all styles upfront. Full rendering loads the kern classes
  // separately in prewarmStyle().
  if (!metadataOnly) {
    for (uint8_t si = 0; si < MAX_STYLES; si++) {
      if (!(styleMask & (1 << si)) || !styles_[si].present) continue;
      auto& s = styles_[si];

      loadStyleLigatures(s);
      if (s.ligaturePairs && s.header.ligaturePairCount > 0) {
        for (uint8_t li = 0; li < s.header.ligaturePairCount && cpCount < MAX_PAGE_GLYPHS; li++) {
          uint32_t leftCp = s.ligaturePairs[li].pair >> 16;
          uint32_t rightCp = s.ligaturePairs[li].pair & 0xFFFF;
          uint32_t outCp = s.ligaturePairs[li].ligatureCp;

          if (!std::binary_search(codepoints, codepoints + cpCount, leftCp) ||
              !std::binary_search(codepoints, codepoints + cpCount, rightCp))
            continue;
          insertCodepoint(outCp);
        }
      }
    }
  }

  // Prewarm each requested style
  int totalMissed = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (!(styleMask & (1 << si)) || !styles_[si].present) continue;
    totalMissed += prewarmStyle(si, codepoints, cpCount, metadataOnly, includeKerning);
  }

  stats_.prewarmTotalMs = millis() - startMs;
  return totalMissed;
}

int SdCardFont::failPrewarm(const int missed) {
  lastPrewarmFailed_ = true;
  return missed;
}

int SdCardFont::prewarmStyle(uint8_t styleIdx, const uint32_t* codepoints, uint32_t cpCount, bool metadataOnly,
                             const bool includeKerning) {
  auto& s = styles_[styleIdx];

  // Idle-prewarm hit: mini data persists across PrewarmScopes (resetStyleMiniData
  // keeps it), so when the previous scope -- typically the idle prewarm of this
  // exact page -- already loaded every requested codepoint the font covers, this
  // page needs zero SD reads. A mini built metadata-only cannot serve a full
  // request (no bitmaps). Any uncovered codepoint falls through to the rebuild.
  if (s.miniGlyphCount > 0 && !(s.miniMetadataOnly && !metadataOnly)) {
    bool covered = true;
    int missedInMini = 0;
    for (uint32_t i = 0; i < cpCount && covered; i++) {
      const uint32_t cp = codepoints[i];
      bool inMini = false;
      for (uint32_t iv = 0; iv < s.miniIntervalCount; iv++) {
        if (cp < s.miniIntervals[iv].first) break;  // intervals sorted ascending
        if (cp <= s.miniIntervals[iv].last) {
          inMini = true;
          break;
        }
      }
      if (inMini) continue;
      if (findGlobalGlyphIndex(s, cp) < 0) {
        missedInMini++;  // not in font coverage: the rebuild couldn't load it either
      } else {
        covered = false;
      }
    }
    if (covered) {
      if (!metadataOnly) {
        loadStyleLigatures(s);
        if (includeKerning && !s.miniKernBuilt) {
          // At most MAX_PAGE_GLYPHS * 4 bytes, transient: keep this off the task stack.
          auto resident = makeUniqueNoThrow<uint32_t[]>(s.miniGlyphCount);
          uint32_t count = 0;
          if (resident) {
            for (uint32_t iv = 0; iv < s.miniIntervalCount; ++iv) {
              for (uint32_t cp = s.miniIntervals[iv].first; cp <= s.miniIntervals[iv].last && count < s.miniGlyphCount;
                   ++cp) {
                resident[count++] = cp;
              }
            }
          } else {
            LOG_ERR("SDCF", "Failed to allocate resident kern codepoints (%" PRIu32 ")", s.miniGlyphCount);
          }
          const bool ok = buildMiniKernMatrix(s, resident ? resident.get() : codepoints, resident ? count : cpCount);
          s.miniKernBuilt = ok && resident != nullptr;
        }
        // Dictionary requests hide kerning but retain the cached matrix for the reader.
        // A failed kern build still publishes successfully loaded ligatures.
        applyKernLigaturePointers(s, s.miniData, includeKerning);
      }
      return missedInMini;
    }
  }

  // Preserve the glyphs already resident in the mini arena when rebuilding.
  // A page body and its CJK status-bar title are warmed separately; replacing
  // the arena made each pass evict the other and repeat SD reads forever.
  // Bound the union to MAX_PAGE_GLYPHS so the retained render cache remains
  // within the same memory ceiling as a single dense page.
  std::unique_ptr<uint32_t[]> unionCps;
  bool incremental = false;
  if (s.miniGlyphCount > 0 && s.miniIntervalCount > 0 && ESP.getFreeHeap() < MINI_RETAIN_MIN_FREE_HEAP) {
    const uint32_t unionMaxCount = s.miniGlyphCount + cpCount;
    const uint32_t avgBitmapBytes =
        (s.miniBitmapUsed > 0 && s.miniGlyphCount > 0) ? s.miniBitmapUsed / s.miniGlyphCount : 64;
    const uint32_t estimatedArenaBytes = unionMaxCount * (static_cast<uint32_t>(sizeof(EpdGlyph)) + avgBitmapBytes);
    constexpr uint32_t UNION_PRESSURE_HEADROOM = 12U * 1024U;
    if (estimatedArenaBytes + UNION_PRESSURE_HEADROOM > ESP.getFreeHeap()) {
      freeStyleMiniData(s);
    }
  }
  if (s.miniGlyphCount > 0 && s.miniIntervalCount > 0) {
    const uint32_t unionMax = s.miniGlyphCount + cpCount;
    unionCps = makeUniqueNoThrow<uint32_t[]>(unionMax);
    if (unionCps) {
      uint32_t count = 0;
      uint32_t intervalIndex = 0;
      uint32_t intervalCodepoint = s.miniIntervals[0].first;
      bool intervalActive = true;
      uint32_t requestIndex = 0;
      while ((intervalActive || requestIndex < cpCount) && count < unionMax) {
        uint32_t next;
        if (intervalActive && (requestIndex >= cpCount || intervalCodepoint <= codepoints[requestIndex])) {
          next = intervalCodepoint;
          if (requestIndex < cpCount && codepoints[requestIndex] == intervalCodepoint) requestIndex++;
          if (intervalCodepoint < s.miniIntervals[intervalIndex].last) {
            intervalCodepoint++;
          } else if (++intervalIndex < s.miniIntervalCount) {
            intervalCodepoint = s.miniIntervals[intervalIndex].first;
          } else {
            intervalActive = false;
          }
        } else {
          next = codepoints[requestIndex++];
        }
        unionCps[count++] = next;
      }
      if (!intervalActive && requestIndex >= cpCount && count <= MAX_PAGE_GLYPHS) {
        // A full resident mini cannot be replaced with metadata-only entries.
        metadataOnly = metadataOnly && s.miniMetadataOnly;
        codepoints = unionCps.get();
        cpCount = count;
        // Metadata-only caches keep file offsets, so promoting one to rendered
        // bitmaps still uses the cold rebuild path.
        incremental = metadataOnly || !s.miniMetadataOnly;
      }
    } else {
      LOG_ERR("SDCF", "Failed to allocate resident glyph union (%" PRIu32 ")", unionMax);
      return failPrewarm(static_cast<int>(cpCount));
    }
  }

  // Map codepoints to global glyph indices for this style
  struct CpGlyphMapping {
    uint32_t codepoint;
    int32_t globalIndex;
  };
  auto mappings = makeUniqueNoThrow<CpGlyphMapping[]>(cpCount);
  if (!mappings) {
    LOG_ERR("SDCF", "Failed to allocate mapping array for style %u", styleIdx);
    return failPrewarm(static_cast<int>(cpCount));
  }

  uint32_t validCount = 0;
  for (uint32_t i = 0; i < cpCount; i++) {
    int32_t idx = findGlobalGlyphIndex(s, codepoints[i]);
    if (idx >= 0) {
      mappings[validCount].codepoint = codepoints[i];
      mappings[validCount].globalIndex = idx;
      validCount++;
    }
  }
  int missed = static_cast<int>(cpCount - validCount);

  if (validCount == 0) {
    freeStyleMiniData(s);
    s.epdFont.data = &s.stubData;
    return missed;
  }

  // Stage at most 512 glyphs + intervals (14 KiB) off-stack. Keeping the old
  // metadata until commit makes read/OOM failures harmless to resident glyphs.
  // Under pressure retain the existing cold, free-before-grow rebuild policy.
  const uint32_t stagedBytes = validCount * (sizeof(EpdGlyph) + sizeof(EpdUnicodeInterval));
  if (incremental && (ESP.getFreeHeap() < stagedBytes + MINI_RETAIN_MIN_FREE_HEAP ||
                      ESP.getMaxAllocHeap() < MINI_RETAIN_MIN_MAX_ALLOC_HEAP)) {
    incremental = false;
  }
  std::unique_ptr<EpdUnicodeInterval[]> stagedIntervals;
  std::unique_ptr<EpdGlyph[]> stagedGlyphs;
  if (incremental) {
    stagedIntervals = makeUniqueNoThrow<EpdUnicodeInterval[]>(validCount);
    stagedGlyphs = makeUniqueNoThrow<EpdGlyph[]>(validCount);
    if (!stagedIntervals || !stagedGlyphs) {
      LOG_ERR("SDCF", "Failed to stage incremental font metadata (%" PRIu32 " glyphs)", validCount);
      return failPrewarm(static_cast<int>(cpCount));
    }
  } else {
    s.miniIntervalCount = 0;
    s.miniGlyphCount = 0;
    s.miniBitmapUsed = 0;
    s.miniKernLeftEntryCount = 0;
    s.miniKernRightEntryCount = 0;
    s.miniKernLeftClassCount = 0;
    s.miniKernRightClassCount = 0;
    memset(&s.miniData, 0, sizeof(s.miniData));
    s.epdFont.data = &s.stubData;
    if (!ensureArrayCapacity(s.miniIntervals, s.miniIntervalCapacity, validCount) ||
        !ensureArrayCapacity(s.miniGlyphs, s.miniGlyphCapacity, validCount)) {
      LOG_ERR("SDCF", "Failed to allocate mini metadata for style %u", styleIdx);
      freeStyleMiniData(s);
      return failPrewarm(static_cast<int>(cpCount));
    }
  }
  auto* intervals = incremental ? stagedIntervals.get() : s.miniIntervals;
  auto* glyphs = incremental ? stagedGlyphs.get() : s.miniGlyphs;
  uint32_t intervalCount = 0;
  uint32_t rangeStart = 0;
  for (uint32_t i = 1; i <= validCount; i++) {
    if (i == validCount || mappings[i].codepoint != mappings[i - 1].codepoint + 1) {
      intervals[intervalCount++] = {mappings[rangeStart].codepoint, mappings[i - 1].codepoint, rangeStart};
      rangeStart = i;
    }
  }

  // Read only missing entries; resident glyphs already have mini-bitmap offsets.
  auto readOrder = makeUniqueNoThrow<uint32_t[]>(validCount);
  if (!readOrder) {
    LOG_ERR("SDCF", "Failed to allocate read order for style %u", styleIdx);
    if (!incremental) freeStyleMiniData(s);
    return failPrewarm(static_cast<int>(cpCount));
  }
  uint32_t readCount = 0;
  uint32_t residentInterval = 0;
  for (uint32_t i = 0; i < validCount; ++i) {
    const uint32_t cp = mappings[i].codepoint;
    if (incremental) {
      while (residentInterval < s.miniIntervalCount && s.miniIntervals[residentInterval].last < cp) {
        ++residentInterval;
      }
      if (residentInterval < s.miniIntervalCount && s.miniIntervals[residentInterval].first <= cp) {
        const auto& iv = s.miniIntervals[residentInterval];
        glyphs[i] = s.miniGlyphs[iv.offset + cp - iv.first];
        continue;
      }
    }
    readOrder[readCount++] = i;
  }
  std::sort(readOrder.get(), readOrder.get() + readCount,
            [&](uint32_t a, uint32_t b) { return mappings[a].globalIndex < mappings[b].globalIndex; });

  HalFile file;
  const auto failed = [&]() {
    file.close();
    if (!incremental) freeStyleMiniData(s);
    return failPrewarm(static_cast<int>(cpCount));
  };
  if (!Storage.openFileForRead("SDCF", filePath_, file)) {
    LOG_ERR("SDCF", "Failed to reopen .cpfont for prewarm (style %u)", styleIdx);
    return failed();
  }

  unsigned long sdStart = millis();
  uint32_t seekCount = 0;

  // Read glyph metadata. lastReadIndex tracks sequential reads to skip redundant
  // seeks; INT32_MIN guarantees the first iteration always seeks to the correct
  // offset (otherwise when gIdx == 0, the "gIdx != lastReadIndex + 1" check would
  // be false and we'd read from the file's current position — the header — which
  // decodes to a garbage EpdGlyph with a massive advanceX, inflating any word
  // containing that codepoint beyond page width).
  int32_t lastReadIndex = INT32_MIN;
  for (uint32_t i = 0; i < readCount; i++) {
    uint32_t mapIdx = readOrder[i];
    int32_t gIdx = mappings[mapIdx].globalIndex;

    uint32_t fileOff = s.glyphsFileOffset + static_cast<uint32_t>(gIdx) * sizeof(EpdGlyph);
    if (gIdx != lastReadIndex + 1) {
      if (!file.seekSet(fileOff)) {
        LOG_ERR("SDCF", "Prewarm: failed to seek to glyph %" PRId32 " (style %u)", gIdx, styleIdx);
        return failed();
      }
      seekCount++;
    }
    if (file.read(reinterpret_cast<uint8_t*>(&glyphs[mapIdx]), sizeof(EpdGlyph)) != sizeof(EpdGlyph)) {
      LOG_ERR("SDCF", "Prewarm: short glyph read (style %u, glyph %" PRId32 ")", styleIdx, gIdx);
      return failed();
    }
    if (!glyphEntryValid(s, glyphs[mapIdx], mappings[mapIdx].codepoint)) glyphs[mapIdx] = EpdGlyph{};
    lastReadIndex = gIdx;
  }

  // Mapping is no longer needed once glyph metadata has been read. Releasing
  // it before the bitmap request leaves a larger contiguous heap region.
  mappings.reset();
  uint32_t loadedBitmapBytes = 0;
  uint32_t totalBitmapSize = incremental ? s.miniBitmapUsed : 0;
  HeapByteBuffer stagedBitmap;

  if (!metadataOnly) {
    for (uint32_t i = 0; i < readCount; i++) {
      loadedBitmapBytes += glyphs[readOrder[i]].dataLength;
    }
    totalBitmapSize += loadedBitmapBytes;
    if (incremental) {
      if (totalBitmapSize > s.miniBitmapCapacity) {
        // A temporary replacement retains the old pixels until I/O succeeds.
        // The live old buffer is included in the allocator's free-space snapshot;
        // require the font reserve before admitting this extra payload.
        stagedBitmap = allocateMiniBitmap(totalBitmapSize, true);
        if (!stagedBitmap) {
          LOG_ERR("SDCF", "Failed to stage mini bitmap (%" PRIu32 " bytes) for style %u", totalBitmapSize, styleIdx);
          return failed();
        }
        memcpy(stagedBitmap.get(), s.miniBitmap.get(), s.miniBitmapUsed);
      }
    } else {
      // Preserve cold rebuild's smaller peak: this list is reconstructible once
      // all metadata is loaded, so release it before a growing bitmap allocation.
      if (totalBitmapSize > s.miniBitmapCapacity) readOrder.reset();
      if (!ensureBitmapCapacity(s, totalBitmapSize)) {
        LOG_ERR("SDCF", "Failed to allocate mini bitmap (%" PRIu32 " bytes) for style %u", totalBitmapSize, styleIdx);
        return failed();
      }
      if (!readOrder) {
        readOrder = makeUniqueNoThrow<uint32_t[]>(readCount);
        if (!readOrder) {
          LOG_ERR("SDCF", "Failed to allocate bitmap read order for style %u", styleIdx);
          return failed();
        }
        for (uint32_t i = 0; i < readCount; ++i) readOrder[i] = i;
      }
    }
    uint8_t* bitmap = stagedBitmap ? stagedBitmap.get() : s.miniBitmap.get();

    // Read bitmap data sorted by file offset
    std::sort(readOrder.get(), readOrder.get() + readCount,
              [&](uint32_t a, uint32_t b) { return glyphs[a].dataOffset < glyphs[b].dataOffset; });

    // Nearby glyphs share one SD read through a PSRAM buffer held only for this
    // prewarm. No PSRAM (simulator) or no room keeps the one-read-per-glyph path.
    constexpr size_t BITMAP_BATCH_BYTES = 16 * 1024;
    constexpr size_t BITMAP_BATCH_MAX_GAP = 1024;
    const auto batch = readCount > 1 && MemoryBudget::canAllocatePsram(BITMAP_BATCH_BYTES)
                           ? makePsramByteBufferNoThrow(BITMAP_BATCH_BYTES)
                           : HeapByteBuffer{};
    uint64_t batchStart = 0;
    uint64_t batchEnd = 0;
    uint32_t miniBitmapOffset = incremental ? s.miniBitmapUsed : 0;
    uint32_t lastBitmapEnd = UINT32_MAX;
    for (uint32_t i = 0; i < readCount; i++) {
      uint32_t mapIdx = readOrder[i];
      EpdGlyph& glyph = glyphs[mapIdx];

      if (glyph.dataLength == 0) {
        glyph.dataOffset = miniBitmapOffset;
        continue;
      }

      uint32_t fileOff = s.bitmapFileOffset + glyph.dataOffset;
      if (batch && glyph.dataLength <= BITMAP_BATCH_BYTES) {
        const uint64_t glyphEnd = static_cast<uint64_t>(fileOff) + glyph.dataLength;
        if (fileOff < batchStart || glyphEnd > batchEnd) {
          // Extend over following glyphs (sorted by offset) while gaps stay small.
          batchStart = fileOff;
          batchEnd = glyphEnd;
          for (uint32_t next = i + 1; next < readCount; ++next) {
            const auto& candidate = glyphs[readOrder[next]];
            if (!candidate.dataLength) continue;
            const uint64_t start = static_cast<uint64_t>(s.bitmapFileOffset) + candidate.dataOffset;
            const uint64_t end = start + candidate.dataLength;
            if (start > batchEnd + BITMAP_BATCH_MAX_GAP || end - batchStart > BITMAP_BATCH_BYTES) break;
            batchEnd = std::max(batchEnd, end);
          }
          const auto bytes = static_cast<size_t>(batchEnd - batchStart);
          if (batchStart != lastBitmapEnd) {
            if (!file.seekSet(batchStart)) {
              LOG_ERR("SDCF", "Prewarm: failed to seek to bitmap batch (style %u)", styleIdx);
              return failed();
            }
            seekCount++;
          }
          if (file.read(batch.get(), bytes) != static_cast<int>(bytes)) {
            LOG_ERR("SDCF", "Prewarm: short bitmap batch (style %u)", styleIdx);
            return failed();
          }
          lastBitmapEnd = static_cast<uint32_t>(batchEnd);
        }
        memcpy(bitmap + miniBitmapOffset, batch.get() + (fileOff - batchStart), glyph.dataLength);
      } else {
        if (fileOff != lastBitmapEnd) {
          if (!file.seekSet(fileOff)) {
            LOG_ERR("SDCF", "Prewarm: failed to seek to bitmap (style %u)", styleIdx);
            return failed();
          }
          seekCount++;
        }
        if (file.read(bitmap + miniBitmapOffset, glyph.dataLength) != static_cast<int>(glyph.dataLength)) {
          LOG_ERR("SDCF", "Prewarm: short bitmap read (style %u)", styleIdx);
          return failed();
        }
        lastBitmapEnd = fileOff + glyph.dataLength;
      }

      glyph.dataOffset = miniBitmapOffset;
      miniBitmapOffset += glyph.dataLength;
    }
  }

  uint32_t sdTime = millis() - sdStart;
  readOrder.reset();
  file.close();

  if (incremental) {
    s.epdFont.data = &s.stubData;
    delete[] s.miniIntervals;
    delete[] s.miniGlyphs;
    // PerStyle owns these arrays and frees them in freeStyleMiniData().
    s.miniIntervals = stagedIntervals.release();
    s.miniGlyphs = stagedGlyphs.release();
    s.miniIntervalCapacity = s.miniGlyphCapacity = validCount;
    if (stagedBitmap) {
      s.miniBitmap = std::move(stagedBitmap);
      s.miniBitmapCapacity = totalBitmapSize;
      s.miniBitmapPool = byteBufferPool(s.miniBitmap.get());
    }
  }
  s.miniIntervalCount = intervalCount;
  s.miniGlyphCount = validCount;
  s.miniBitmapUsed = metadataOnly ? 0 : totalBitmapSize;

  // Ligatures stay available to dictionary text even when kerning is disabled.
  // Kern failures must not discard successful ligatures.
  bool ligaturesOk = false;
  s.miniKernBuilt = false;
  if (!metadataOnly) {
    ligaturesOk = loadStyleLigatures(s);
    if (includeKerning) s.miniKernBuilt = buildMiniKernMatrix(s, codepoints, cpCount);
  }

  // Populate miniData and swap
  s.miniMetadataOnly = metadataOnly;
  s.miniHysteresisPending = !metadataOnly;  // one hysteresis evaluation per rebuild
  memset(&s.miniData, 0, sizeof(s.miniData));
  s.miniData.bitmap = metadataOnly ? nullptr : s.miniBitmap.get();
  s.miniData.glyph = s.miniGlyphs;
  s.miniData.intervals = s.miniIntervals;
  s.miniData.intervalCount = s.miniIntervalCount;
  s.miniData.advanceY = s.header.advanceY;
  s.miniData.ascender = s.header.ascender;
  s.miniData.descender = s.header.descender;
  s.miniData.is2Bit = s.header.is2Bit;
  if (ligaturesOk || s.miniKernBuilt) {
    applyKernLigaturePointers(s, s.miniData, includeKerning);
  }
  s.miniData.glyphMissHandler = &SdCardFont::onGlyphMiss;
  s.miniData.glyphMissCtx = &overflowCtx_[styleIdx];
  s.miniData.coverageHandler = &SdCardFont::onCoverageQuery;

  s.epdFont.data = &s.miniData;

  // Accumulate stats
  stats_.sdReadTimeMs += sdTime;
  stats_.seekCount += seekCount;
  stats_.uniqueGlyphs += readCount;
  stats_.bitmapBytes += loadedBitmapBytes;

  return missed;
}

// --- Cache management ---

void SdCardFont::clearCache() {
  clearOverflow();
  // Note: advance table is intentionally preserved here. It persists across
  // layout passes so repeated section indexing amortizes SD reads. Use
  // clearPersistentCache() to wipe it.
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!styles_[i].present) continue;
    resetStyleMiniData(styles_[i]);
    applyGlyphMissCallback(i);
  }
}

void SdCardFont::releaseForLowMemory(const bool preserveAdvanceTable) {
  clearOverflow();
  if (!preserveAdvanceTable) {
    clearPersistentCache();
  }

  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (!styles_[i].present) continue;
    freeStyleMiniData(styles_[i]);
    freeStyleLigatures(styles_[i]);
    freeStyleKernClasses(styles_[i]);
    applyGlyphMissCallback(i);
  }
}

// --- Advance table ---

void SdCardFont::clearPersistentCache() {
  if (contentMetrics_) std::fill_n(contentMetrics_.get(), CONTENT_METRICS_CACHE_SIZE, ContentMetricsEntry{});
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    delete[] advanceTable_[i];
    advanceTable_[i] = nullptr;
    advanceTableSize_[i] = 0;
    advanceTableCapacity_[i] = 0;
  }
}

bool SdCardFont::advanceTableLookup(uint8_t styleIdx, uint32_t codepoint, uint16_t* outAdvance) const {
  const AdvanceEntry* table = advanceTable_[styleIdx];
  const uint32_t size = advanceTableSize_[styleIdx];
  if (!table || size == 0) return false;
  uint32_t lo = 0, hi = size;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (table[mid].codepoint < codepoint) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo < size && table[lo].codepoint == codepoint) {
    if (outAdvance) *outAdvance = table[lo].advanceX;
    return true;
  }
  return false;
}

bool SdCardFont::ensureAdvanceTableCapacity(const uint8_t styleIdx, const uint32_t needed) {
  if (advanceTableCapacity_[styleIdx] >= needed) return true;

  uint32_t newCapacity = advanceTableCapacity_[styleIdx] == 0 ? 1 : advanceTableCapacity_[styleIdx];
  while (newCapacity < needed && newCapacity < ADVANCE_CACHE_LIMIT) {
    newCapacity <<= 1;
  }
  if (newCapacity > ADVANCE_CACHE_LIMIT) newCapacity = ADVANCE_CACHE_LIMIT;

  auto* replacement = makeUniqueNoThrow<AdvanceEntry[]>(newCapacity).release();
  if (!replacement) {
    LOG_ERR("SDCF", "Advance table grow failed (%u bytes, style %u, free=%" PRIu32 ", maxAlloc=%" PRIu32 ")",
            static_cast<unsigned>(newCapacity * sizeof(AdvanceEntry)), styleIdx, ESP.getFreeHeap(),
            ESP.getMaxAllocHeap());
    return false;
  }
  if (advanceTable_[styleIdx] && advanceTableSize_[styleIdx] > 0) {
    memcpy(replacement, advanceTable_[styleIdx], advanceTableSize_[styleIdx] * sizeof(AdvanceEntry));
  }

  delete[] advanceTable_[styleIdx];
  advanceTable_[styleIdx] = replacement;
  advanceTableCapacity_[styleIdx] = newCapacity;
  return true;
}

void SdCardFont::mergeIntoAdvanceTable(const uint8_t styleIdx, const AdvanceEntry* sortedNew, const uint32_t newCount) {
  if (newCount == 0) return;
  const uint32_t oldSize = advanceTableSize_[styleIdx];
  if (oldSize >= ADVANCE_CACHE_LIMIT) return;  // already full

  // Cap the merged size at ADVANCE_CACHE_LIMIT. Anything past the cap is
  // dropped from the tail of the sorted merge — a deterministic, bounded loss
  // that doesn't bias which codepoints get cached on subsequent passes.
  uint32_t mergedCap = oldSize + newCount;
  if (mergedCap > ADVANCE_CACHE_LIMIT) mergedCap = ADVANCE_CACHE_LIMIT;

  if (!ensureAdvanceTableCapacity(styleIdx, mergedCap)) return;
  // Merge backwards in spare capacity (no transient merged copy), dropping
  // the largest entries past the cap before writing.
  AdvanceEntry* table = advanceTable_[styleIdx];
  uint32_t drop = oldSize + newCount - mergedCap;
  uint32_t i = oldSize, j = newCount, k = oldSize + newCount;
  while (j > 0) {
    const bool takeNew = i == 0 || sortedNew[j - 1].codepoint >= table[i - 1].codepoint;
    const AdvanceEntry entry = takeNew ? sortedNew[--j] : table[--i];
    --k;
    if (drop > 0)
      --drop;
    else
      table[k] = entry;
  }
  advanceTableSize_[styleIdx] = mergedCap;
}

bool SdCardFont::hasAdvanceTable() const {
  for (uint8_t i = 0; i < MAX_STYLES; i++) {
    if (advanceTableSize_[i] > 0) return true;
  }
  return false;
}

uint16_t SdCardFont::getAdvance(uint32_t codepoint, uint8_t style) const {
  style &= (MAX_STYLES - 1);
  if (!advanceTable_[style]) return 0;
  const AdvanceEntry* table = advanceTable_[style];
  const uint32_t size = advanceTableSize_[style];
  // Binary search sorted by codepoint
  uint32_t lo = 0, hi = size;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (table[mid].codepoint < codepoint) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo < size && table[lo].codepoint == codepoint) {
    return table[lo].advanceX;
  }
  return 0;
}

// Given a sorted array of unique codepoints, resolve glyph indices per style,
// batch-read advanceX from SD, and merge into the persistent advance table.
// Caller owns the codepoints buffer.
int SdCardFont::fetchAdvancesForCodepoints(uint32_t* codepoints, uint32_t cpCount, uint8_t styleMask) {
  int totalMissed = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (!(styleMask & (1 << si)) || !styles_[si].present) continue;
    const auto& s = styles_[si];

    if (advanceTableSize_[si] >= ADVANCE_CACHE_LIMIT) {
      bool cacheMissesRequestedCodepoint = false;
      for (uint32_t i = 0; i < cpCount; i++) {
        if (!advanceTableLookup(si, codepoints[i], nullptr)) {
          cacheMissesRequestedCodepoint = true;
          break;
        }
      }
      if (!cacheMissesRequestedCodepoint) continue;

      advanceTableSize_[si] = 0;
      LOG_DBG("SDCF", "Advance table style %u: reset full cache for active text (capacity=%" PRIu32 ")", si,
              advanceTableCapacity_[si]);
    }

    // For each codepoint in `codepoints`, skip those already cached, then
    // resolve to a glyph index. Build a parallel array sorted by glyph index
    // for sequential SD reads.
    struct CpIdx {
      uint32_t codepoint;
      int32_t glyphIndex;
    };
    std::unique_ptr<CpIdx[]> mappings(new (std::nothrow) CpIdx[cpCount]);
    if (!mappings) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to allocate mappings for style %u", si);
      totalMissed += cpCount;
      continue;
    }

    uint32_t needCount = 0;
    uint32_t missedThisStyle = 0;
    const int32_t replacementIdx = findGlobalGlyphIndex(s, REPLACEMENT_GLYPH);
    for (uint32_t i = 0; i < cpCount; i++) {
      const uint32_t cp = codepoints[i];
      if (advanceTableLookup(si, cp, nullptr)) continue;  // already cached
      int32_t idx = findGlobalGlyphIndex(s, cp);
      if (idx < 0) {
        if (replacementIdx < 0) {
          missedThisStyle++;
          continue;
        }
        idx = replacementIdx;
      }
      mappings[needCount].codepoint = cp;
      mappings[needCount].glyphIndex = idx;
      needCount++;
    }
    totalMissed += static_cast<int>(missedThisStyle);

    if (needCount == 0) continue;

    // Sort by glyph index so SD reads are mostly sequential.
    std::sort(mappings.get(), mappings.get() + needCount,
              [](const CpIdx& a, const CpIdx& b) { return a.glyphIndex < b.glyphIndex; });

    // Open file once and read advanceX for each needed glyph.
    HalFile file;
    if (!Storage.openFileForRead("SDCF", filePath_, file)) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to open .cpfont for style %u", si);
      continue;
    }

    std::unique_ptr<AdvanceEntry[]> staged(new (std::nothrow) AdvanceEntry[needCount]);
    if (!staged) {
      LOG_ERR("SDCF", "buildAdvanceTable: failed to allocate staging for style %u", si);
      file.close();
      continue;
    }

    uint32_t fetched = 0;
    EpdGlyph tempGlyph;
    int32_t lastReadIndex = INT32_MIN;
    for (uint32_t i = 0; i < needCount; i++) {
      int32_t gIdx = mappings[i].glyphIndex;
      uint32_t fileOff = s.glyphsFileOffset + static_cast<uint32_t>(gIdx) * sizeof(EpdGlyph);
      if (gIdx != lastReadIndex + 1) {
        if (!file.seekSet(fileOff)) {
          LOG_ERR("SDCF", "buildAdvanceTable: failed to seek to glyph %" PRId32 " (style %u)", gIdx, si);
          break;
        }
      }
      if (file.read(reinterpret_cast<uint8_t*>(&tempGlyph), sizeof(EpdGlyph)) != sizeof(EpdGlyph)) {
        LOG_ERR("SDCF", "buildAdvanceTable: short glyph read (style %u, glyph %" PRId32 ")", si, gIdx);
        break;
      }
      lastReadIndex = gIdx;
      staged[fetched].codepoint = mappings[i].codepoint;
      staged[fetched].advanceX = glyphEntryValid(s, tempGlyph, mappings[i].codepoint) ? tempGlyph.advanceX : 0;
      fetched++;
    }
    file.close();

    if (fetched > 0) {
      // Sort staged by codepoint, then merge into the persistent table.
      std::sort(staged.get(), staged.get() + fetched,
                [](const AdvanceEntry& a, const AdvanceEntry& b) { return a.codepoint < b.codepoint; });
      mergeIntoAdvanceTable(si, staged.get(), fetched);
    }
  }

  return totalMissed;
}

template <typename Iter>
int SdCardFont::buildAdvanceTableRange(Iter begin, Iter end, bool includeSpace, bool includeHyphen, uint8_t styleMask,
                                       const char* extraText) {
  if (!loaded_) return -1;
  if (leanContent_) return 0;
  styleMask = resolveStyleMask(styleMask);
  if (styleMask == 0) return 0;

  unsigned long startMs = millis();

  // Grow before transient layout scratch so the persistent table does not occupy its freed hole.
  for (uint8_t si = 0; si < MAX_STYLES; ++si) {
    if (!(styleMask & (1 << si)) || !styles_[si].present) continue;
    const uint32_t size = advanceTableSize_[si];
    if (size < ADVANCE_CACHE_LIMIT && advanceTableCapacity_[si] - size < 64) {
      ensureAdvanceTableCapacity(si, std::min(size + 64, ADVANCE_CACHE_LIMIT));
    }
  }

  // +2 reserved slots for space and hyphen injected after the main scan.
  static constexpr uint32_t MAX_UNIQUE_CODEPOINTS = 4096;
  uint32_t sourceCodepointCount = 0;
  for (auto it = begin; it != end && sourceCodepointCount < MAX_UNIQUE_CODEPOINTS; ++it) {
    sourceCodepointCount += countUtf8Codepoints(asCStr(*it), MAX_UNIQUE_CODEPOINTS - sourceCodepointCount);
  }
  if (extraText && sourceCodepointCount < MAX_UNIQUE_CODEPOINTS) {
    sourceCodepointCount += countUtf8Codepoints(extraText, MAX_UNIQUE_CODEPOINTS - sourceCodepointCount);
  }
  const uint32_t capacity = sourceCodepointCount + 2;
  auto codepoints = makeUniqueNoThrow<uint32_t[]>(capacity);
  if (!codepoints) {
    LOG_ERR("SDCF", "buildAdvanceTable: failed to allocate codepoint buffer (%u bytes)",
            static_cast<unsigned>(capacity * sizeof(uint32_t)));
    return -1;
  }
  bool hitCap = false;
  // Unique codepoints never exceed the source count, itself capped at
  // MAX_UNIQUE_CODEPOINTS; the two extra slots stay free for space and hyphen.
  UniqueCodepointSet uniqueCodepoints(codepoints.get(), sourceCodepointCount);

  for (auto it = begin; it != end && !hitCap; ++it) {
    hitCap = collectUniqueCodepoints(asCStr(*it), uniqueCodepoints);
  }
  if (extraText && !hitCap) {
    hitCap = collectUniqueCodepoints(extraText, uniqueCodepoints);
  }
  uint32_t cpCount = uniqueCodepoints.finish();

  // Check both against the sorted set before appending either.
  const bool addSpace =
      includeSpace && !std::binary_search(codepoints.get(), codepoints.get() + cpCount, static_cast<uint32_t>(' '));
  const bool addHyphen =
      includeHyphen && !std::binary_search(codepoints.get(), codepoints.get() + cpCount, static_cast<uint32_t>('-'));
  if (addSpace) codepoints[cpCount++] = ' ';
  if (addHyphen) codepoints[cpCount++] = '-';

  if (hitCap) {
    LOG_ERR("SDCF", "buildAdvanceTable: unique codepoint cap (%lu) hit, layout may be approximate",
            MAX_UNIQUE_CODEPOINTS);
  }
  std::sort(codepoints.get(), codepoints.get() + cpCount);
  int totalMissed = fetchAdvancesForCodepoints(codepoints.get(), cpCount, styleMask);
  stats_.prewarmTotalMs = millis() - startMs;
  return totalMissed;
}

int SdCardFont::buildAdvanceTable(const char* utf8Text, uint8_t styleMask, const char* extraText) {
  return buildAdvanceTableRange(&utf8Text, &utf8Text + 1, false, false, styleMask, extraText);
}

int SdCardFont::buildAdvanceTable(const std::deque<std::string>& words, bool includeHyphen, uint8_t styleMask,
                                  const char* extraText) {
  return buildAdvanceTableRange(words.begin(), words.end(), words.size() > 1, includeHyphen, styleMask, extraText);
}

int SdCardFont::buildAdvanceTableForCodepoints(const uint32_t* sourceCodepoints, uint32_t cpCount, bool includeSpace,
                                               bool includeHyphen, uint8_t styleMask) {
  if (!loaded_) return -1;
  if (leanContent_) return 0;
  styleMask = resolveStyleMask(styleMask);
  if (styleMask == 0) return 0;

  const unsigned long startMs = millis();
  // Grow before transient layout scratch so the persistent table does not occupy its freed hole.
  for (uint8_t si = 0; si < MAX_STYLES; ++si) {
    if (!(styleMask & (1 << si)) || !styles_[si].present) continue;
    const uint32_t size = advanceTableSize_[si];
    if (size < ADVANCE_CACHE_LIMIT && advanceTableCapacity_[si] - size < 64) {
      ensureAdvanceTableCapacity(si, std::min(size + 64, ADVANCE_CACHE_LIMIT));
    }
  }

  const uint32_t extraCount = (includeSpace ? 1U : 0U) + (includeHyphen ? 1U : 0U);
  std::unique_ptr<uint32_t[]> codepoints(new (std::nothrow) uint32_t[cpCount + extraCount]);
  if (!codepoints) {
    LOG_ERR("SDCF", "buildAdvanceTableForCodepoints: failed to allocate codepoint buffer (%u bytes)",
            static_cast<unsigned>((cpCount + extraCount) * sizeof(uint32_t)));
    return -1;
  }

  uint32_t outCount = 0;
  for (uint32_t i = 0; i < cpCount; ++i) {
    const uint32_t cp = sourceCodepoints[i];
    if (cp == 0 || utf8IsVariationSelector(cp)) continue;
    codepoints[outCount++] = cp;
  }
  if (includeSpace) codepoints[outCount++] = ' ';
  if (includeHyphen) codepoints[outCount++] = '-';

  std::sort(codepoints.get(), codepoints.get() + outCount);
  outCount = static_cast<uint32_t>(std::unique(codepoints.get(), codepoints.get() + outCount) - codepoints.get());
  const int totalMissed = fetchAdvancesForCodepoints(codepoints.get(), outCount, styleMask);
  stats_.prewarmTotalMs = millis() - startMs;
  return totalMissed;
}

// --- Stats ---

void SdCardFont::logStats(const char* label) {
  LOG_DBG("SDCF",
          "[%s] total=%" PRIu32 "ms sd_read=%" PRIu32 "ms seeks=%" PRIu32 " glyphs=%" PRIu32 " bitmap=%" PRIu32
          " bytes",
          label, stats_.prewarmTotalMs, stats_.sdReadTimeMs, stats_.seekCount, stats_.uniqueGlyphs, stats_.bitmapBytes);
}

void SdCardFont::resetStats() { stats_ = Stats{}; }

// --- Public accessors ---

EpdFont* SdCardFont::getEpdFont(uint8_t style) {
  style &= (MAX_STYLES - 1);
  if (!styles_[style].present) return nullptr;
  return &styles_[style].epdFont;
}

uint8_t SdCardFont::resolveStyle(uint8_t style) const {
  static const uint8_t kFallbacks[MAX_STYLES][MAX_STYLES] = {
      // REGULAR: REGULAR -> BOLD -> ITALIC -> BOLD_ITALIC
      {EpdFontFamily::REGULAR, EpdFontFamily::BOLD, EpdFontFamily::ITALIC, EpdFontFamily::BOLD_ITALIC},
      // BOLD: BOLD -> REGULAR -> BOLD_ITALIC -> ITALIC
      {EpdFontFamily::BOLD, EpdFontFamily::REGULAR, EpdFontFamily::BOLD_ITALIC, EpdFontFamily::ITALIC},
      // ITALIC: ITALIC -> REGULAR -> BOLD_ITALIC -> BOLD
      {EpdFontFamily::ITALIC, EpdFontFamily::REGULAR, EpdFontFamily::BOLD_ITALIC, EpdFontFamily::BOLD},
      // BOLD_ITALIC: BOLD_ITALIC -> BOLD -> ITALIC -> REGULAR
      {EpdFontFamily::BOLD_ITALIC, EpdFontFamily::BOLD, EpdFontFamily::ITALIC, EpdFontFamily::REGULAR},
  };

  const uint8_t styleBits = style & (MAX_STYLES - 1);
  for (uint8_t candidate : kFallbacks[styleBits]) {
    if (styles_[candidate].present) return candidate;
  }
  return EpdFontFamily::REGULAR;
}

uint8_t SdCardFont::resolveStyleMask(uint8_t styleMask) const {
  uint8_t resolvedMask = 0;
  for (uint8_t si = 0; si < MAX_STYLES; si++) {
    if (styleMask & (1 << si)) {
      resolvedMask |= static_cast<uint8_t>(1u << resolveStyle(si));
    }
  }
  return resolvedMask;
}

// --- On-demand glyph loading (overflow buffer) ---

const EpdGlyph* SdCardFont::onGlyphMiss(void* ctx, uint32_t codepoint) {
  auto* oc = static_cast<OverflowContext*>(ctx);
  auto* self = oc->self;
  uint8_t styleIdx = oc->styleIdx;

  if (!self->loaded_ || styleIdx >= MAX_STYLES || !self->styles_[styleIdx].present) return nullptr;
  const auto& s = self->styles_[styleIdx];
  if (!s.fullIntervals && !s.bmpIntervals) return nullptr;

  if (self->metricsDepth_ && self->contentMetrics_) {
    const int32_t index = self->findGlobalGlyphIndex(s, codepoint);
    return index < 0 ? nullptr : self->contentGlyphMetrics(codepoint, styleIdx, index);
  }

  // The lean path shares one bitmap: only the most recently read slot still
  // owns valid pixels. Repeated metric/draw queries for that glyph reuse it.
  const uint32_t latest = (self->overflowNext_ + OVERFLOW_CAPACITY - 1) % OVERFLOW_CAPACITY;
  for (uint32_t i = 0; i < self->overflowCount_; i++) {
    if (self->leanContent_ && i != latest) continue;
    if (self->overflow_[i].codepoint == codepoint && self->overflow_[i].styleIdx == styleIdx) {
      return &self->overflow_[i].glyph;
    }
  }

  // A failed read may overwrite the shared scratch; do not reuse its old key.
  if (self->leanContent_ && self->overflowCount_) self->overflow_[latest].codepoint = 0;

  // Look up global glyph index via full intervals
  int32_t globalIdx = self->findGlobalGlyphIndex(s, codepoint);
  if (globalIdx < 0) return nullptr;

  // Pick overflow slot (ring buffer). Read into temporaries first so the
  // existing slot stays valid if SD I/O fails. Bookkeeping (count/next)
  // is deferred until after all I/O succeeds to avoid inconsistent state.
  uint32_t slot = self->overflowNext_;
  bool wasAtCapacity = (self->overflowCount_ == OVERFLOW_CAPACITY);

  // Read glyph metadata into temporary
  HalFile file;
  if (!Storage.openFileForRead("SDCF", self->filePath_, file)) {
    LOG_ERR("SDCF", "Overflow: failed to open .cpfont");
    return nullptr;
  }

  EpdGlyph tempGlyph = {};
  uint32_t glyphFileOff = s.glyphsFileOffset + static_cast<uint32_t>(globalIdx) * sizeof(EpdGlyph);
  if (!file.seekSet(glyphFileOff)) {
    LOG_ERR("SDCF", "Overflow: failed to seek to glyph for U+%04" PRIX32 " style %u", codepoint, styleIdx);
    file.close();
    return nullptr;
  }
  if (file.read(reinterpret_cast<uint8_t*>(&tempGlyph), sizeof(EpdGlyph)) != sizeof(EpdGlyph)) {
    LOG_ERR("SDCF", "Overflow: failed to read glyph metadata for U+%04" PRIX32 " style %u", codepoint, styleIdx);
    return nullptr;
  }

  if (!self->glyphEntryValid(s, tempGlyph, codepoint)) tempGlyph = EpdGlyph{};

  // Read bitmap data into temporary (if any)
  uint8_t* tempBitmap = nullptr;
  if (tempGlyph.dataLength > 0) {
    if (self->leanContent_ && tempGlyph.dataLength > self->contentBitmapBytes_) {
      LOG_ERR("SDCF", "Content bitmap changed beyond its fixed scratch");
      file.close();
      return nullptr;
    }
    tempBitmap = self->leanContent_ ? self->contentBitmap_.get() : new (std::nothrow) uint8_t[tempGlyph.dataLength];
    if (!tempBitmap) {
      LOG_ERR("SDCF", "Overflow: failed to allocate %u bytes for U+%04" PRIX32 " bitmap", tempGlyph.dataLength,
              codepoint);
      return nullptr;
    }
    if (!file.seekSet(s.bitmapFileOffset + tempGlyph.dataOffset)) {
      LOG_ERR("SDCF", "Overflow: failed to seek to bitmap for U+%04" PRIX32, codepoint);
      if (!self->leanContent_) delete[] tempBitmap;
      file.close();
      return nullptr;
    }
    if (file.read(tempBitmap, tempGlyph.dataLength) != static_cast<int>(tempGlyph.dataLength)) {
      LOG_ERR("SDCF", "Overflow: failed to read bitmap for U+%04" PRIX32, codepoint);
      if (!self->leanContent_) delete[] tempBitmap;
      return nullptr;
    }
  }

  // All reads succeeded — commit to slot and advance ring buffer
  file.close();
  if (wasAtCapacity) {
    if (!self->leanContent_) delete[] self->overflow_[slot].bitmap;
  } else {
    self->overflowCount_++;
  }
  self->overflowNext_ = (slot + 1) % OVERFLOW_CAPACITY;
  self->overflow_[slot].glyph = tempGlyph;
  self->overflow_[slot].bitmap = tempBitmap;
  self->overflow_[slot].codepoint = codepoint;
  self->overflow_[slot].styleIdx = styleIdx;

  return &self->overflow_[slot].glyph;
}

bool SdCardFont::isOverflowGlyph(const EpdGlyph* glyph) const {
  for (uint32_t i = 0; i < overflowCount_; i++) {
    if (&overflow_[i].glyph == glyph) return true;
  }
  return false;
}

const uint8_t* SdCardFont::getOverflowBitmap(const EpdGlyph* glyph) const {
  for (uint32_t i = 0; i < overflowCount_; i++) {
    if (&overflow_[i].glyph == glyph) {
      return overflow_[i].bitmap;
    }
  }
  return nullptr;
}

SdCardFont* SdCardFont::fromMissCtx(void* ctx) { return static_cast<OverflowContext*>(ctx)->self; }
