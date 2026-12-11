#include "csv_model.hpp"

#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace slate;

void check(bool ok, const char* msg) {
    if (!ok) throw std::runtime_error(msg);
}

Document doc_from(std::string_view text) {
    Document d;
    d.replace(0, 0, text);
    return d;
}

void test_basic_rfc4180() {
    auto doc = doc_from(
        "\xEF\xBB\xBFName,Price,Notes,Flag\r\n"
        "\"Widget, Deluxe\",$12.50,\"Line 1\r\nLine \"\"2\"\"\",true\r\n"
        "Plain,-42.0,Simple,false\r\n"
        "Ragged,100\n"
        "Extra,50,ok,yes,overflow1,overflow2\r"
        ",0,,\n");
    std::vector<std::string> widest;
    auto idx = csv_probe(doc, &widest);
    check(idx.complete, "small CSV indexed synchronously");
    check(idx.has_header && idx.header_offset == 3, "UTF-8 BOM skipped");
    check(idx.columns.size() == 6, "column count expanded for ragged wider row");
    check(idx.columns[0].name == "Name", "header 0 stripped BOM");
    check(idx.columns[1].name == "Price", "header 1");
    check(!idx.columns[0].numeric, "text column left-aligned");
    check(idx.columns[1].numeric, "currency/number column detected as numeric");
    check(idx.indexed_rows == 5, "exact data row count with mixed CRLF/LF/CR");

    CsvRowBuffer buf;
    csv_read_rows(doc, idx.data_offset, 10, 0, buf);
    check(buf.rows.size() == 5, "parsed all 5 data rows");
    check(buf.cell_text(buf.rows[0], 0) == "Widget, Deluxe", "quoted comma");
    check(buf.cell_text(buf.rows[0], 1) == "$12.50", "currency field");
    check(buf.cell_text(buf.rows[0], 2) == "Line 1\r\nLine \"2\"", "multiline + escaped quote");
    check(buf.cell_text(buf.rows[0], 3) == "true", "4th column");
    check(buf.rows[2].cell_count == 2, "ragged short row");
    check(buf.cell_text(buf.rows[3], 4) == "overflow1", "ragged wide row col 4");
    check(buf.cell_text(buf.rows[3], 5) == "overflow2", "ragged wide row col 5");
    check(buf.rows[4].cell_count == 4 && buf.cell_text(buf.rows[4], 0).empty() &&
          buf.cell_text(buf.rows[4], 1) == "0" && buf.cell_text(buf.rows[4], 3).empty(),
          "empty cells preserved");

    // Display formatting for multiline cell
    std::string disp;
    const auto& ml = buf.cells[buf.rows[0].cell_begin + 2];
    check((ml.flags & CsvCellMultiline) != 0, "multiline flag set");
    check(csv_format_display_cell(buf.text(ml), ml.flags, disp), "multiline formatted");
    check(disp == "Line 1 ↵ Line \"2\"", "multiline arrow replacement");

    // TSV extraction
    const auto single = csv_extract_tsv(doc, idx, buf.rows[0].byte_start, 1, 2, 2, false);
    check(single == "Line 1\r\nLine \"2\"", "single cell copy returns raw unescaped text");
    const auto range = csv_extract_tsv(doc, idx, buf.rows[0].byte_start, 2, 0, 1, true);
    check(range == "Name\tPrice\nWidget, Deluxe\t$12.50\nPlain\t-42.0", "range copy outputs TSV");
}

void test_edge_cases() {
    // Empty file
    {
        Document empty;
        auto idx = csv_probe(empty);
        check(idx.empty() && idx.complete && idx.columns.empty() && idx.indexed_rows == 0, "empty CSV");
    }
    // Header only without trailing newline
    {
        auto doc = doc_from("a,b,c");
        auto idx = csv_probe(doc);
        check(idx.has_header && idx.complete && idx.columns.size() == 3 && idx.indexed_rows == 0, "header-only no LF");
    }
    // Header only with trailing CRLF
    {
        auto doc = doc_from("a,b\r\n");
        auto idx = csv_probe(doc);
        check(idx.has_header && idx.complete && idx.columns.size() == 2 && idx.indexed_rows == 0, "header-only CRLF");
    }
    // Stray quotes inside unquoted fields (common real-world messy CSV)
    {
        auto doc = doc_from("item,size\n12\" monitor,299\n5\" pipe,10\n\"quoted\",20\n");
        auto idx_simd = csv_probe(doc);
        idx_simd.complete = false;
        check(csv_build_index(doc, idx_simd, {}, csv_default_index_limit, true), "simd build");
        auto idx_scalar = csv_probe(doc);
        idx_scalar.complete = false;
        check(csv_build_index(doc, idx_scalar, {}, csv_default_index_limit, false), "scalar build");
        check(idx_simd.indexed_rows == 3 && idx_scalar.indexed_rows == 3, "stray unquoted quotes don't corrupt parity");
        check(idx_simd.checkpoints.size() == idx_scalar.checkpoints.size(), "same checkpoints");
    }
    // Invalid UTF-8 sanitized cleanly
    {
        std::string bad = "a,b\nval,\xff\xfe\x80ok\n";
        auto doc = doc_from(bad);
        auto idx = csv_probe(doc);
        CsvRowBuffer buf;
        csv_read_rows(doc, idx.data_offset, 5, 0, buf);
        std::string disp;
        const auto& cell = buf.cells[buf.rows[0].cell_begin + 1];
        check((cell.flags & CsvCellNonAscii) != 0, "invalid utf8 flagged non-ascii");
        check(csv_format_display_cell(buf.text(cell), cell.flags, disp), "invalid utf8 sanitized");
        check(disp.find("ok") != std::string::npos, "valid suffix preserved");
    }
}

void test_simd_vs_scalar_differential() {
    // Construct a nasty > 300 KiB CSV with quotes, escaped quotes, multiline quotes,
    // CRLF, LF, bare CR, stray mid-field quotes, empty lines, and boundary crossings at 64B and 256KiB!
    std::mt19937 rng(20261210);
    std::string csv = "id,label,desc,amount\r\n";
    for (int i = 0; i < 6500; ++i) {
        const int mode = rng() % 10;
        const char* eol = (i % 7 == 0) ? "\r\n" : (i % 19 == 0 && mode != 4 ? "\r" : "\n");
        if (i > 0 && !csv.empty() && csv.back() == '\r' && mode == 4) {
            csv += "x,y,z,0\n";
            continue;
        }
        if (mode == 0) {
            csv += std::to_string(i) + ",\"alpha, \"\"beta\"\"\",\"multi\nline\r\nfield\"," + std::to_string(i * 3) + eol;
        } else if (mode == 1) {
            csv += std::to_string(i) + ",\"\",\"\"\"quoted\"\"\",0" + eol;
        } else if (mode == 2) {
            csv += std::to_string(i) + ",12\" screen,5\" cable,42.5" + eol;
        } else if (mode == 3) {
            // Pad to hit exact 64-byte boundaries with quotes & CRLF!
            std::string pad(static_cast<std::size_t>(rng() % 70), 'x');
            csv += std::to_string(i) + ",\"" + pad + "\"," + pad + ",1" + eol;
        } else if (mode == 4) {
            csv += std::string(eol); // empty row
        } else {
            csv += std::to_string(i) + ",plain_label,ordinary_value," + std::to_string(i) + eol;
        }
    }
    // No trailing newline on final row!
    csv += "999999,tail,\"final\"\"row\",777";

    auto doc = doc_from(csv);
    auto simd = csv_probe(doc);
    simd.complete = false;
    check(csv_build_index(doc, simd, {}, csv_default_index_limit, true), "simd differential build");

    auto scalar = csv_probe(doc);
    scalar.complete = false;
    check(csv_build_index(doc, scalar, {}, csv_default_index_limit, false), "scalar differential build");

    check(simd.complete && scalar.complete, "both complete");
    check(simd.indexed_rows == scalar.indexed_rows, "SIMD and scalar agree on exact row count");
    check(simd.indexed_rows == 6501, "expected 6501 data rows");
    check(simd.checkpoints.size() == scalar.checkpoints.size(), "same checkpoint count");
    for (std::size_t i = 0; i < simd.checkpoints.size(); ++i) {
        check(simd.checkpoints[i].offset == scalar.checkpoints[i].offset &&
              simd.checkpoints[i].data_row == scalar.checkpoints[i].data_row,
              "SIMD and scalar checkpoint offsets match bit-for-bit");
    }

    // Verify random-access seeking and backward/forward stepping match exact parsed rows.
    for (std::uint64_t target : {0ULL, 1ULL, 63ULL, 64ULL, 65ULL, 1000ULL, 4321ULL, 6500ULL}) {
        const auto off = csv_offset_for_row(doc, simd, target);
        CsvRowBuffer rb;
        csv_read_rows(doc, off, 1, target, rb);
        check(rb.rows.size() == 1, "random row seek readable");
        const auto loc = csv_locate_offset(doc, simd, off + (rb.rows[0].byte_end > off ? 1 : 0));
        check(loc.data_row == target && loc.row_offset == off, "csv_locate_offset round-trip exact");
    }
    const auto back = csv_step_rows(doc, simd, csv_offset_for_row(doc, simd, 500), 500, -17);
    check(back.data_row == 483 && back.row_offset == csv_offset_for_row(doc, simd, 483), "step backward indexed");
}

void test_checkpoint_thinning_and_5gib_sparse() {
    // 1. Test checkpoint memory cap thinning (16384 * 64 = >1M rows? Use smaller test with 1.1M tiny rows?
    // Even 1.1M tiny "1,2\n" rows is only 4.4 MiB and runs in < 5 ms!).
    {
        std::string tiny;
        tiny.reserve(4500000);
        tiny += "a,b\n";
        for (int i = 0; i < 1100000; ++i) tiny += "1,2\n";
        auto doc = doc_from(tiny);
        auto idx = csv_probe(doc);
        idx.complete = false;
        check(csv_build_index(doc, idx, {}, csv_default_index_limit, true), "1.1M row index");
        check(idx.complete && idx.indexed_rows == 1100000, "exact 1.1M rows");
        check(idx.checkpoints.size() <= csv_max_checkpoints, "checkpoints strictly bounded <= 16384");
        check(idx.checkpoint_stride == 128, "stride doubled once from 64 to 128");
        const auto off = csv_offset_for_row(doc, idx, 1099999);
        CsvRowBuffer rb;
        csv_read_rows(doc, off, 1, 1099999, rb);
        check(rb.rows.size() == 1 && rb.cell_text(rb.rows[0], 0) == "1" && rb.cell_text(rb.rows[0], 1) == "2",
              "seek to row 1,100,000 works after thinning");
    }

    // 2. Test 5 GiB sparse CSV file (64-bit offsets, unindexed tail seek & step)!
    char tmpl[] = "/tmp/slate-csv-5g-XXXXXX";
    const int fd = ::mkstemp(tmpl);
    check(fd >= 0, "create sparse CSV");
    struct Clean { fs::path p; ~Clean() { std::error_code ec; fs::remove(p, ec); } } clean{tmpl};
    const std::uint64_t total_size = (std::uint64_t{5} << 30) + 4096;
    check(::ftruncate(fd, static_cast<off_t>(total_size)) == 0, "ftruncate 5 GiB");
    const std::string head = "col1,col2,col3\nrow1,10,alpha\nrow2,20,beta\n";
    const std::string tail = "\ntail1,900,omega\ntail2,901,end\n";
    check(::pwrite(fd, head.data(), head.size(), 0) == static_cast<ssize_t>(head.size()), "write head");
    check(::pwrite(fd, tail.data(), tail.size(), static_cast<off_t>(total_size - tail.size())) ==
          static_cast<ssize_t>(tail.size()), "write tail");
    ::close(fd);

    Document huge;
    huge.open(tmpl);
    auto idx = csv_probe(huge);
    check(idx.has_header && !idx.complete && idx.columns.size() == 3, "5 GiB probe fast and partial");
    // Index only a small 1 MiB prefix so tail is unindexed.
    check(csv_build_index(huge, idx, {}, 1024 * 1024, true), "prefix index succeeds");
    check(!idx.complete && idx.indexed_bytes <= 1024 * 1024 + head.size(), "stopped cleanly at byte limit");

    // Seek directly to the 5 GiB tail!
    const auto tail_loc = csv_locate_offset(huge, idx, total_size - 5);
    check(tail_loc.data_row == csv_unknown_row, "tail beyond index uses unknown row marker");
    CsvRowBuffer rb;
    csv_read_rows(huge, tail_loc.row_offset, 2, tail_loc.data_row, rb);
    check(rb.rows.size() == 1 && rb.cell_text(rb.rows[0], 0) == "tail2" && rb.cell_text(rb.rows[0], 2) == "end",
          "read last row at 5 GiB");

    // Step backward one row at 5 GiB!
    const auto prev = csv_step_rows(huge, idx, tail_loc.row_offset, tail_loc.data_row, -1);
    csv_read_rows(huge, prev.row_offset, 2, prev.data_row, rb);
    check(rb.rows.size() == 2 && rb.cell_text(rb.rows[0], 0) == "tail1" && rb.cell_text(rb.rows[1], 0) == "tail2",
          "step backward at 5 GiB reads preceding row cleanly");
}

} // namespace

int main() {
    try {
        test_basic_rfc4180();
        test_edge_cases();
        test_simd_vs_scalar_differential();
        test_checkpoint_thinning_and_5gib_sparse();
        std::cout << "csv_model_test passed\n";
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << "\n";
        return 1;
    }
}
