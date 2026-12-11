#pragma once

#include "document.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace slate {

constexpr std::uint64_t csv_unknown_row = std::numeric_limits<std::uint64_t>::max();
constexpr std::size_t csv_max_record_bytes = 256 * 1024;
constexpr std::uint32_t csv_max_columns = 4096;
constexpr std::size_t csv_max_checkpoints = 16384; // 256 KiB hard cap (16 bytes each)
constexpr std::uint64_t csv_default_index_limit = 128ULL * 1024 * 1024; // 128 MiB

enum CsvCellFlags : std::uint8_t {
    CsvCellNone = 0,
    CsvCellInArena = 1 << 0,   // offset points into arena rather than raw buffer
    CsvCellMultiline = 1 << 1, // original field contained \r or \n
    CsvCellNonAscii = 1 << 2,  // contains bytes < 0x20 or >= 0x7F
    CsvCellTruncated = 1 << 3, // record/field hit safety cap
};

struct CsvCell {
    std::uint32_t offset = 0;
    std::uint32_t length = 0;
    std::uint8_t flags = CsvCellNone;
};

struct CsvRow {
    std::uint64_t byte_start = 0;
    std::uint64_t byte_end = 0;
    std::uint64_t byte_next = 0;
    std::uint64_t row_number = csv_unknown_row; // 0-based data row index
    std::uint32_t cell_begin = 0;
    std::uint32_t cell_count = 0;
};

struct CsvCheckpoint {
    std::uint64_t offset = 0;
    std::uint64_t data_row = 0;
};

struct CsvColumnMeta {
    std::string name;
    bool numeric = false;
    std::uint32_t sample_max_bytes = 0;
};

struct CsvIndex {
    std::uint64_t file_size = 0;
    std::uint64_t header_offset = 0; // 3 if UTF-8 BOM present, else 0
    std::uint64_t data_offset = 0;   // byte offset of first data row
    std::uint64_t indexed_bytes = 0; // furthest byte offset indexed with exact row numbers
    std::uint64_t indexed_rows = 0;  // number of data rows in [data_offset, indexed_bytes)
    std::uint32_t checkpoint_stride = 64;
    bool has_header = false;
    bool complete = false;           // true when entire file has been indexed
    std::vector<CsvColumnMeta> columns;
    std::vector<CsvCheckpoint> checkpoints; // sorted by offset & data_row, capped at csv_max_checkpoints

    bool empty() const { return !has_header && file_size == 0; }
};

// Reusable zero-allocation container for a parsed viewport window of CSV rows.
class CsvRowBuffer {
public:
    void clear();
    std::string_view text(const CsvCell& cell) const;
    std::string_view cell_text(const CsvRow& row, std::uint32_t col) const;

    std::uint64_t window_origin = 0;
    std::string raw;
    std::string arena;
    std::vector<CsvCell> cells;
    std::vector<CsvRow> rows;
};

// Synchronously inspect the start of the document (<= 64 KiB) to build header metadata,
// column alignment heuristics, and complete indexing immediately for small files.
// Also populates `sample_texts` (optional, per column) with representative longest samples
// so the UI can compute accurate initial column widths without re-reading disk.
CsvIndex csv_probe(const Document& doc,
                   std::vector<std::string>* sample_widest = nullptr,
                   std::size_t sample_row_limit = 256);

// Stream-index data rows starting from `initial.indexed_bytes` up to `byte_limit` (or EOF).
// Cancellable; respects `csv_max_checkpoints` memory cap via in-place 2x thinning.
// `use_simd` allows benchmarks to compare SIMD vs scalar scanning directly.
bool csv_build_index(const Document& doc,
                     CsvIndex& index,
                     const std::function<bool()>& cancelled = {},
                     std::uint64_t byte_limit = csv_default_index_limit,
                     bool use_simd = true);

// Parse up to `max_rows` consecutive CSV rows starting at `byte_offset` into `out`.
// `row_number_hint` is assigned to the first parsed row (and incremented per row if known).
// Reuses `out`'s internal storage to avoid steady-state heap allocations.
void csv_read_rows(const Document& doc,
                   std::uint64_t byte_offset,
                   std::size_t max_rows,
                   std::uint64_t row_number_hint,
                   CsvRowBuffer& out);

// Locate the byte offset of data row `target_row` (requires `target_row < index.indexed_rows`).
std::uint64_t csv_offset_for_row(const Document& doc,
                                 const CsvIndex& index,
                                 std::uint64_t target_row);

// Locate the start offset and (if indexed) data row index containing `byte_offset`.
struct CsvLocation {
    std::uint64_t row_offset = 0;
    std::uint64_t data_row = csv_unknown_row;
};
CsvLocation csv_locate_offset(const Document& doc,
                              const CsvIndex& index,
                              std::uint64_t byte_offset);

// Step forward or backward by `delta` rows from `current_offset` (works anywhere in a 5+ GiB file).
CsvLocation csv_step_rows(const Document& doc,
                          const CsvIndex& index,
                          std::uint64_t current_offset,
                          std::uint64_t current_row,
                          std::int64_t delta);

// Format a single raw cell for single-line display (replacing \r\n/\n/\r/\t/controls and invalid UTF-8).
// Returns empty if `raw_text` is already clean displayable text (fast path!).
bool csv_format_display_cell(std::string_view raw_text, std::uint8_t flags, std::string& out);

// Copy a rectangular range of cells [r0..r1] x [c0..c1] (data row indices or byte offsets) as TSV.
// Throws std::runtime_error if output would exceed `max_bytes`.
std::string csv_extract_tsv(const Document& doc,
                            const CsvIndex& index,
                            std::uint64_t first_row_offset,
                            std::uint64_t row_count,
                            std::uint32_t col_begin,
                            std::uint32_t col_end,
                            bool include_header,
                            std::size_t max_bytes = 16 * 1024 * 1024);

} // namespace slate
