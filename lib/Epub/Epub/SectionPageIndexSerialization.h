#pragma once

#include <Serialization.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>

#include "SectionPageIndex.h"

struct SectionPageIndexOffsets {
  uint32_t page = 0;
  uint32_t anchorMap = 0;
  uint32_t paragraph = 0;
  uint32_t listItem = 0;
  uint32_t visibleText = 0;
};

// Find the first page whose sorted LUT value is >= target. Reading one small
// run at a time avoids a storage seek and HAL read for every 16-bit entry.
inline std::optional<uint16_t> findSectionPageAtOrAfter(FsFile& file, const uint32_t entriesOffset,
                                                        const uint16_t count, const uint16_t target) {
  if (count == 0 || !file.seek(entriesOffset)) return std::nullopt;

  constexpr uint16_t CHUNK_ENTRIES = 64;
  uint16_t entries[CHUNK_ENTRIES];  // 128 bytes on stack, independent of chapter length.
  uint32_t start = 0;
  while (start < count) {
    const auto chunkCount = static_cast<uint16_t>(std::min<uint32_t>(CHUNK_ENTRIES, count - start));
    const size_t chunkBytes = static_cast<size_t>(chunkCount) * sizeof(uint16_t);
    if (file.read(entries, chunkBytes) != static_cast<int>(chunkBytes)) {
      return std::nullopt;
    }
    for (uint16_t i = 0; i < chunkCount; ++i) {
      if (entries[i] >= target) return static_cast<uint16_t>(start + i);
    }
    start += chunkCount;
  }

  // Match the historic behavior: targets after the final LUT value map to the
  // last page in the section.
  return static_cast<uint16_t>(count - 1);
}

// Writes one LUT column in 64-entry runs: one SD write per run instead of one
// per 2-4 byte field. The run buffer is at most 256 bytes of stack.
template <typename T, typename Field>
bool writeSectionPageIndexColumn(FsFile& file, const SectionPageIndex& index, Field&& field) {
  constexpr size_t RUN_ENTRIES = 64;
  T run[RUN_ENTRIES];
  for (size_t start = 0; start < index.size(); start += RUN_ENTRIES) {
    const size_t count = std::min(RUN_ENTRIES, index.size() - start);
    for (size_t i = 0; i < count; ++i) run[i] = field(index[start + i]);
    const size_t bytes = count * sizeof(T);
    if (file.write(reinterpret_cast<const uint8_t*>(run), bytes) != bytes) return false;
  }
  return true;
}

// Writes section-cache lookup tables column by column. The chunked index's
// in-memory ownership is deliberately not part of the persisted format.
template <typename AnchorMapWriter>
bool writeSectionPageIndex(FsFile& file, const SectionPageIndex& index, AnchorMapWriter&& writeAnchorMap,
                           SectionPageIndexOffsets& offsets) {
  if (index.size() > SectionPageIndex::kMaxEntries) return false;
  for (size_t i = 0; i < index.size(); ++i) {
    if (index[i].fileOffset == 0) return false;
  }

  offsets.page = static_cast<uint32_t>(file.position());
  if (!writeSectionPageIndexColumn<uint32_t>(file, index, [](const auto& e) { return e.fileOffset; })) return false;

  offsets.anchorMap = static_cast<uint32_t>(file.position());
  if (!std::forward<AnchorMapWriter>(writeAnchorMap)(file)) return false;

  offsets.paragraph = static_cast<uint32_t>(file.position());
  const uint16_t count = static_cast<uint16_t>(index.size());
  if (!serialization::tryWritePod(file, count) ||
      !writeSectionPageIndexColumn<uint16_t>(file, index, [](const auto& e) { return e.paragraphIndex; }))
    return false;

  offsets.listItem = static_cast<uint32_t>(file.position());
  if (!writeSectionPageIndexColumn<uint16_t>(file, index, [](const auto& e) { return e.listItemIndex; })) return false;

  offsets.visibleText = static_cast<uint32_t>(file.position());
  return writeSectionPageIndexColumn<uint32_t>(file, index, [](const auto& e) { return e.visibleTextOffset; }) &&
         writeSectionPageIndexColumn<uint32_t>(file, index, [](const auto& e) { return e.referenceTextOffset; });
}
