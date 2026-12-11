#include "csv_model.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <stdexcept>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define SLATE_CSV_X86 1
#elif defined(__ARM_NEON)
#include <arm_neon.h>
#define SLATE_CSV_NEON 1
#endif

namespace slate {
namespace {

using Offset = std::uint64_t;
constexpr std::size_t probe_bytes = 64 * 1024;
constexpr std::size_t index_chunk_bytes = 256 * 1024;

inline bool is_ascii_printable(unsigned char c) {
    return c >= 0x20 && c < 0x7f;
}

// Fast RFC 4180 numeric heuristic for right-aligning numeric columns.
// Accepts optional +/-, currency symbols ($€£¥), thousands separators, decimal, %, scientific notation.
bool looks_numeric(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    if (s.empty() || s.size() > 40) return false;

    std::size_t i = 0;
    if (s[i] == '+' || s[i] == '-') ++i;
    if (i < s.size() && (s[i] == '$' || s[i] == '(')) {
        if (s[i] == '(' && s.back() == ')') s.remove_suffix(1);
        ++i;
        if (i < s.size() && s[i] == '$') ++i;
    } else if (i + 2 <= s.size() && static_cast<unsigned char>(s[i]) == 0xc2 &&
               (static_cast<unsigned char>(s[i + 1]) == 0xa3 || static_cast<unsigned char>(s[i + 1]) == 0xa5)) {
        i += 2; // £ or ¥
    } else if (i + 3 <= s.size() && static_cast<unsigned char>(s[i]) == 0xe2 &&
               static_cast<unsigned char>(s[i + 1]) == 0x82 &&
               static_cast<unsigned char>(s[i + 2]) == 0xac) {
        i += 3; // €
    }
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;

    bool has_digit = false;
    bool has_dot = false;
    bool has_exp = false;
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (c >= '0' && c <= '9') {
            has_digit = true;
        } else if (c == ',' && !has_dot && !has_exp && has_digit) {
            continue;
        } else if (c == '.' && !has_dot && !has_exp) {
            has_dot = true;
        } else if ((c == 'e' || c == 'E') && has_digit && !has_exp && i + 1 < s.size()) {
            has_exp = true;
            has_digit = false;
            if (s[i + 1] == '+' || s[i + 1] == '-') ++i;
        } else if (c == '%' && i + 1 == s.size() && has_digit) {
            continue;
        } else {
            return false;
        }
    }
    return has_digit;
}

// Parse one RFC 4180 record starting at `pos` inside `buf` (whose byte offset in the file is `buf_origin`).
// Appends cells to `out.cells` (and unescaped text to `out.arena` only when needed) and pushes a CsvRow.
// Returns the next byte position in `buf` (relative to `buf.data()`).
std::size_t parse_single_record(std::string_view buf,
                                Offset buf_origin,
                                Offset file_size,
                                std::size_t pos,
                                Offset row_number,
                                CsvRowBuffer& out) {
    const std::size_t start_pos = pos;
    const std::size_t limit = std::min(buf.size(), start_pos + csv_max_record_bytes);
    const std::uint32_t cell_begin = static_cast<std::uint32_t>(out.cells.size());

    auto finish_row = [&](std::size_t end_pos, std::size_t next_pos) {
        out.rows.push_back(CsvRow{
            buf_origin + start_pos,
            buf_origin + end_pos,
            buf_origin + next_pos,
            row_number,
            cell_begin,
            static_cast<std::uint32_t>(out.cells.size()) - cell_begin,
        });
        return next_pos;
    };

    const char* data = buf.data();
    bool expect_field = true;
    while (expect_field) {
        expect_field = false;
        const bool store_cell = (out.cells.size() - cell_begin) < csv_max_columns;

        if (pos >= limit) {
            if (store_cell) out.cells.push_back({static_cast<std::uint32_t>(pos), 0, CsvCellNone});
            break;
        }

        if (data[pos] == '"') {
            // Quoted RFC 4180 field.
            ++pos;
            const std::size_t content_start = pos;
            bool needs_arena = false;
            std::uint8_t flags = CsvCellNone;
            std::size_t arena_start = 0;

            auto ensure_arena = [&](std::size_t upto) {
                if (!needs_arena) {
                    needs_arena = true;
                    flags |= CsvCellInArena;
                    arena_start = out.arena.size();
                    out.arena.append(data + content_start, upto - content_start);
                }
            };

            bool closed = false;
            std::size_t content_end = content_start;
            while (pos < limit) {
                const char* q = static_cast<const char*>(std::memchr(data + pos, '"', limit - pos));
                const std::size_t chunk_end = q ? static_cast<std::size_t>(q - data) : limit;
                // Check for multiline or non-ASCII in [pos, chunk_end).
                for (std::size_t k = pos; k < chunk_end; ++k) {
                    const unsigned char c = static_cast<unsigned char>(data[k]);
                    if (!is_ascii_printable(c)) {
                        flags |= CsvCellNonAscii;
                        if (c == '\n' || c == '\r') flags |= CsvCellMultiline;
                    }
                }
                if (needs_arena) out.arena.append(data + pos, chunk_end - pos);
                pos = chunk_end;
                if (!q) {
                    // Hit limit without closing quote.
                    content_end = pos;
                    if (buf_origin + pos < file_size) flags |= CsvCellTruncated;
                    break;
                }
                // Found a quote at pos.
                if (pos + 1 < limit && data[pos + 1] == '"') {
                    ensure_arena(pos);
                    out.arena.push_back('"');
                    pos += 2;
                    continue;
                }
                // Closing quote!
                content_end = pos;
                ++pos;
                closed = true;
                break;
            }

            // If anything trails after closing quote before comma/newline (non-standard CSV), consume it.
            if (closed && pos < limit && data[pos] != ',' && data[pos] != '\n' && data[pos] != '\r') {
                ensure_arena(content_end);
                while (pos < limit && data[pos] != ',' && data[pos] != '\n' && data[pos] != '\r') {
                    const unsigned char c = static_cast<unsigned char>(data[pos]);
                    if (!is_ascii_printable(c)) flags |= CsvCellNonAscii;
                    out.arena.push_back(data[pos]);
                    ++pos;
                }
            }

            if (store_cell) {
                if (needs_arena) {
                    out.cells.push_back({static_cast<std::uint32_t>(arena_start),
                                         static_cast<std::uint32_t>(out.arena.size() - arena_start),
                                         flags});
                } else {
                    out.cells.push_back({static_cast<std::uint32_t>(content_start),
                                         static_cast<std::uint32_t>(content_end - content_start),
                                         flags});
                }
            } else if (needs_arena) {
                out.arena.resize(arena_start);
            }

            if (pos < limit && data[pos] == ',') {
                ++pos;
                expect_field = true;
                continue;
            }
            const std::size_t row_end = pos;
            if (pos < limit && data[pos] == '\r') {
                ++pos;
                if (pos < buf.size() && data[pos] == '\n') ++pos;
            } else if (pos < limit && data[pos] == '\n') {
                ++pos;
            }
            return finish_row(row_end, pos);
        }

        // Fast path: unquoted field. Scan until ',', '\n', or '\r'.
        const std::size_t field_start = pos;
        std::uint8_t flags = CsvCellNone;

#ifdef SLATE_CSV_X86
        const __m128i v_comma = _mm_set1_epi8(',');
        const __m128i v_lf = _mm_set1_epi8('\n');
        const __m128i v_cr = _mm_set1_epi8('\r');
        const __m128i v_lo = _mm_set1_epi8(0x20);
        const __m128i v_hi = _mm_set1_epi8(0x7e);
        while (pos + 16 <= limit) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos));
            const __m128i delim = _mm_or_si128(_mm_cmpeq_epi8(v, v_comma),
                                               _mm_or_si128(_mm_cmpeq_epi8(v, v_lf), _mm_cmpeq_epi8(v, v_cr)));
            const unsigned dmask = static_cast<unsigned>(_mm_movemask_epi8(delim));
            // Check non-printable / non-ASCII: c < 0x20 (signed: includes >= 0x80!) or c > 0x7e (0x7f).
            // Since signed byte < 0x20 is true for [0x00..0x1f] AND [0x80..0xff], and == 0x7f catches DEL!
            const __m128i non_ascii = _mm_or_si128(_mm_cmplt_epi8(v, v_lo), _mm_cmpgt_epi8(v, v_hi));
            const unsigned nmask = static_cast<unsigned>(_mm_movemask_epi8(non_ascii));
            if (dmask) {
                const unsigned step = static_cast<unsigned>(__builtin_ctz(dmask));
                if (nmask & ((1u << step) - 1u)) flags |= CsvCellNonAscii;
                pos += step;
                goto field_done;
            }
            if (nmask) flags |= CsvCellNonAscii;
            pos += 16;
        }
#endif
        while (pos < limit) {
            const unsigned char c = static_cast<unsigned char>(data[pos]);
            if (c == ',' || c == '\n' || c == '\r') break;
            if (!is_ascii_printable(c)) flags |= CsvCellNonAscii;
            ++pos;
        }
#ifdef SLATE_CSV_X86
    field_done:
#endif
        if (pos == limit && buf_origin + pos < file_size &&
            (pos >= buf.size() || (data[pos] != ',' && data[pos] != '\n' && data[pos] != '\r'))) {
            flags |= CsvCellTruncated;
        }
        if (store_cell) {
            out.cells.push_back({static_cast<std::uint32_t>(field_start),
                                 static_cast<std::uint32_t>(pos - field_start),
                                 flags});
        }
        if (pos < limit && data[pos] == ',') {
            ++pos;
            expect_field = true;
            continue;
        }
        const std::size_t row_end = pos;
        if (pos < limit && data[pos] == '\r') {
            ++pos;
            if (pos < buf.size() && data[pos] == '\n') ++pos;
        } else if (pos < limit && data[pos] == '\n') {
            ++pos;
        }
        return finish_row(row_end, pos);
    }

    return finish_row(pos, pos);
}

struct IndexScannerState {
    Offset data_rows = 0;
    Offset last_rec_start = 0;
    Offset record_bytes = 0;
    Offset next_checkpoint_row = 0;
    std::uint32_t stride = 64;
    bool in_quote = false;
    bool after_closing_quote = false;
    bool at_field_start = true;
    bool prev_cr = false;
    bool last_checkpoint_is_cr = false;
    std::vector<CsvCheckpoint>* checkpoints = nullptr;

    void maybe_thin() {
        if (checkpoints->size() < csv_max_checkpoints) return;
        std::size_t dst = 0;
        for (std::size_t src = 0; src < checkpoints->size(); src += 2) {
            (*checkpoints)[dst++] = (*checkpoints)[src];
        }
        checkpoints->resize(dst);
        stride *= 2;
        if (next_checkpoint_row % stride != 0) {
            next_checkpoint_row = ((next_checkpoint_row + stride - 1) / stride) * stride;
        }
    }

    inline void record_end(Offset next_start, bool ended_by_cr) {
        ++data_rows;
        last_rec_start = next_start;
        record_bytes = 0;
        last_checkpoint_is_cr = false;
        if (data_rows == next_checkpoint_row) {
            maybe_thin();
            checkpoints->push_back({next_start, data_rows});
            next_checkpoint_row += stride;
            last_checkpoint_is_cr = ended_by_cr;
        }
    }

    inline void absorb_cr_lf(Offset after_lf) {
        last_rec_start = after_lf;
        if (last_checkpoint_is_cr && !checkpoints->empty()) {
            checkpoints->back().offset = after_lf;
            last_checkpoint_is_cr = false;
        }
    }

    void scan_scalar(const char* data, std::size_t len, Offset base) {
        for (std::size_t i = 0; i < len; ++i) {
            const char c = data[i];
            if (prev_cr) {
                prev_cr = false;
                if (c == '\n') {
                    absorb_cr_lf(base + i + 1);
                    at_field_start = true;
                    continue;
                }
            }
            if (after_closing_quote) {
                after_closing_quote = false;
                if (c == '"') {
                    in_quote = true;
                    ++record_bytes;
                    continue;
                }
                in_quote = false;
                // Fall through to handle c outside quote.
            }
            if (in_quote) {
                if (c == '"') {
                    after_closing_quote = true;
                    ++record_bytes;
                    continue;
                }
                ++record_bytes;
                if (record_bytes >= csv_max_record_bytes) {
                    in_quote = false;
                    at_field_start = true;
                    record_end(base + i + 1, false);
                }
                continue;
            }
            if (c == '"' && at_field_start) {
                in_quote = true;
                at_field_start = false;
                ++record_bytes;
                continue;
            }
            if (c == '\n') {
                at_field_start = true;
                record_end(base + i + 1, false);
                continue;
            }
            if (c == '\r') {
                at_field_start = true;
                prev_cr = true;
                record_end(base + i + 1, true);
                continue;
            }
            if (c == ',') {
                at_field_start = true;
                ++record_bytes;
                if (record_bytes >= csv_max_record_bytes) {
                    record_end(base + i + 1, false);
                }
                continue;
            }
            at_field_start = false;
            ++record_bytes;
            if (record_bytes >= csv_max_record_bytes) {
                at_field_start = true;
                record_end(base + i + 1, false);
            }
        }
    }

    inline void emit_mask_ends(std::uint64_t rec_ends, std::uint64_t cr_out, Offset block_base) {
        const unsigned count = static_cast<unsigned>(__builtin_popcountll(rec_ends));
        const Offset until_cp = next_checkpoint_row - data_rows;
        if (until_cp > count) {
            data_rows += count;
            const unsigned last_bit = 63u - static_cast<unsigned>(__builtin_clzll(rec_ends));
            last_rec_start = block_base + last_bit + 1;
            record_bytes = 63u - last_bit;
            last_checkpoint_is_cr = false;
            return;
        }
        std::uint64_t m = rec_ends;
        unsigned last_bit = 0;
        while (m) {
            const unsigned bit = static_cast<unsigned>(__builtin_ctzll(m));
            m &= (m - 1);
            last_bit = bit;
            record_end(block_base + bit + 1, ((cr_out >> bit) & 1ULL) != 0);
        }
        record_bytes = 63u - last_bit;
    }

#ifdef SLATE_CSV_X86
    // SSE2 baseline (always available on x86-64).
    void scan_sse2(const char* data, std::size_t len, Offset base) {
        const __m128i v_q = _mm_set1_epi8('"');
        const __m128i v_lf = _mm_set1_epi8('\n');
        const __m128i v_cr = _mm_set1_epi8('\r');
        const __m128i v_cm = _mm_set1_epi8(',');
        std::size_t i = 0;
        while (i + 64 <= len) {
            const char* p = data + i;
            auto mask64 = [&](__m128i target) -> std::uint64_t {
                std::uint64_t m0 = static_cast<std::uint32_t>(_mm_movemask_epi8(
                    _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)), target)));
                std::uint64_t m1 = static_cast<std::uint32_t>(_mm_movemask_epi8(
                    _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16)), target)));
                std::uint64_t m2 = static_cast<std::uint32_t>(_mm_movemask_epi8(
                    _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32)), target)));
                std::uint64_t m3 = static_cast<std::uint32_t>(_mm_movemask_epi8(
                    _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 48)), target)));
                return m0 | (m1 << 16) | (m2 << 32) | (m3 << 48);
            };
            const std::uint64_t q_mask = mask64(v_q);
            if (!in_quote && !after_closing_quote && q_mask == 0 && record_bytes + 64 < csv_max_record_bytes) {
                std::uint64_t lf_mask = mask64(v_lf);
                const std::uint64_t cr_mask = mask64(v_cr);
                const std::uint64_t cm_mask = mask64(v_cm);
                if (prev_cr) {
                    prev_cr = false;
                    if (lf_mask & 1ULL) {
                        absorb_cr_lf(base + i + 1);
                        lf_mask &= ~1ULL;
                    }
                }
                const std::uint64_t bare_cr = cr_mask & ~(lf_mask >> 1);
                const std::uint64_t rec_ends = lf_mask | bare_cr;
                if (rec_ends) {
                    emit_mask_ends(rec_ends, bare_cr, base + i);
                } else {
                    record_bytes += 64;
                }
                prev_cr = (cr_mask >> 63) != 0;
                at_field_start = (((cm_mask | lf_mask | cr_mask) >> 63) & 1ULL) != 0;
                i += 64;
                continue;
            }
            scan_scalar(p, 64, base + i);
            i += 64;
        }
        if (i < len) scan_scalar(data + i, len - i, base + i);
    }

#if defined(__GNUC__) || defined(__clang__)
    __attribute__((target("avx2,pclmul")))
    void scan_avx2_clmul(const char* data, std::size_t len, Offset base) {
        const __m256i v_q = _mm256_set1_epi8('"');
        const __m256i v_lf = _mm256_set1_epi8('\n');
        const __m256i v_cr = _mm256_set1_epi8('\r');
        const __m256i v_cm = _mm256_set1_epi8(',');
        const __m128i all_ones = _mm_set1_epi8(static_cast<char>(0xff));
        std::size_t i = 0;
        while (i + 64 <= len) {
            if (after_closing_quote) {
                scan_scalar(data + i, 1, base + i);
                ++i;
                continue;
            }
            const char* p = data + i;
            const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
            const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 32));
            const std::uint64_t q_mask =
                static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, v_q)))) |
                (static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(b, v_q)))) << 32);
            if (record_bytes + 64 < csv_max_record_bytes) {
                if (!in_quote && q_mask == 0) {
                    std::uint64_t lf_mask =
                        static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, v_lf)))) |
                        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(b, v_lf)))) << 32);
                    const std::uint64_t cr_mask =
                        static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, v_cr)))) |
                        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(b, v_cr)))) << 32);
                    if (prev_cr) {
                        prev_cr = false;
                        if (lf_mask & 1ULL) {
                            absorb_cr_lf(base + i + 1);
                            lf_mask &= ~1ULL;
                        }
                    }
                    const std::uint64_t bare_cr = cr_mask & ~(lf_mask >> 1);
                    const std::uint64_t rec_ends = lf_mask | bare_cr;
                    if (rec_ends) {
                        emit_mask_ends(rec_ends, bare_cr, base + i);
                    } else {
                        record_bytes += 64;
                    }
                    prev_cr = (cr_mask >> 63) != 0;
                    const char last = p[63];
                    at_field_start = (last == ',' || last == '\n' || last == '\r');
                    i += 64;
                    continue;
                }
                // Quoted block fast path via PCLMULQDQ prefix XOR!
                // If byte 63 is a quote, process bytes 0..62 (advance by 63) so byte 63 becomes
                // byte 0 of the next SIMD block instead of falling back to 64 scalar iterations.
                const bool quote_at_63 = (q_mask >> 63) != 0;
                const std::uint64_t valid_bits = quote_at_63 ? 0x7fffffffffffffffULL : ~0ULL;
                const std::uint64_t qm = q_mask & valid_bits;
                const std::uint64_t prefix = static_cast<std::uint64_t>(
                    _mm_cvtsi128_si64(_mm_clmulepi64_si128(_mm_set_epi64x(0, static_cast<long long>(qm)), all_ones, 0)));
                const std::uint64_t in_q = (prefix ^ (in_quote ? ~0ULL : 0ULL)) & valid_bits;
                const std::uint64_t opening_q = qm & in_q;
                std::uint64_t lf_mask = (
                    static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, v_lf)))) |
                    (static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(b, v_lf)))) << 32)) & valid_bits;
                const std::uint64_t cr_mask = (
                    static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, v_cr)))) |
                    (static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(b, v_cr)))) << 32)) & valid_bits;
                const std::uint64_t cm_mask = (
                    static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, v_cm)))) |
                    (static_cast<std::uint64_t>(static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(b, v_cm)))) << 32)) & valid_bits;
                const std::uint64_t outside = (~in_q) & valid_bits;
                const std::uint64_t delim_out = (cm_mask | lf_mask | cr_mask) & outside;
                const std::uint64_t valid_prev = ((delim_out | qm) << 1) | (at_field_start ? 1ULL : 0ULL);
                if ((opening_q & ~valid_prev) == 0) {
                    const unsigned last_idx = quote_at_63 ? 62u : 63u;
                    // If byte 62 was a quote (only possible if quote_at_63 and last_idx == 62), handle 1 byte via scalar.
                    if (((qm >> last_idx) & 1ULL) == 0) {
                        std::uint64_t lf_out = lf_mask & outside;
                        const std::uint64_t cr_out = cr_mask & outside;
                        if (prev_cr) {
                            prev_cr = false;
                            if (lf_out & 1ULL) {
                                absorb_cr_lf(base + i + 1);
                                lf_out &= ~1ULL;
                            }
                        }
                        const std::uint64_t bare_cr = cr_out & ~(lf_out >> 1);
                        const std::uint64_t rec_ends = lf_out | bare_cr;
                        if (rec_ends) {
                            emit_mask_ends(rec_ends, bare_cr, base + i);
                            if (quote_at_63) --record_bytes;
                        } else {
                            record_bytes += last_idx + 1;
                        }
                        in_quote = ((in_q >> last_idx) & 1ULL) != 0;
                        prev_cr = ((cr_out >> last_idx) & 1ULL) != 0;
                        at_field_start = ((delim_out >> last_idx) & 1ULL) != 0;
                        i += last_idx + 1;
                        continue;
                    }
                }
            }
            scan_scalar(p, 64, base + i);
            i += 64;
        }
        if (i < len) scan_scalar(data + i, len - i, base + i);
    }

    __attribute__((target("avx512f,avx512bw,pclmul")))
    void scan_avx512_clmul(const char* data, std::size_t len, Offset base) {
        const __m512i v_q = _mm512_set1_epi8('"');
        const __m512i v_lf = _mm512_set1_epi8('\n');
        const __m512i v_cr = _mm512_set1_epi8('\r');
        const __m512i v_cm = _mm512_set1_epi8(',');
        const __m128i all_ones = _mm_set1_epi8(static_cast<char>(0xff));
        std::size_t i = 0;

        while (i + 64 <= len) {
            // 256-byte unrolled super-fast path for unquoted LF-only stretches between checkpoints.
            if (!in_quote && !after_closing_quote && !prev_cr) {
                while (i + 256 <= len && record_bytes + 256 < csv_max_record_bytes) {
                    const char* p = data + i;
                    const __m512i v0 = _mm512_loadu_si512(reinterpret_cast<const void*>(p));
                    const __m512i v1 = _mm512_loadu_si512(reinterpret_cast<const void*>(p + 64));
                    const __m512i v2 = _mm512_loadu_si512(reinterpret_cast<const void*>(p + 128));
                    const __m512i v3 = _mm512_loadu_si512(reinterpret_cast<const void*>(p + 192));
                    const std::uint64_t q_any =
                        static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v0, v_q)) |
                        static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v1, v_q)) |
                        static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v2, v_q)) |
                        static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v3, v_q));
                    if (q_any) break;
                    const std::uint64_t cr_any =
                        static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v0, v_cr)) |
                        static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v1, v_cr)) |
                        static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v2, v_cr)) |
                        static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v3, v_cr));
                    if (cr_any) break;
                    const std::uint64_t l0 = static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v0, v_lf));
                    const std::uint64_t l1 = static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v1, v_lf));
                    const std::uint64_t l2 = static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v2, v_lf));
                    const std::uint64_t l3 = static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v3, v_lf));
                    const unsigned total = static_cast<unsigned>(
                        __builtin_popcountll(l0) + __builtin_popcountll(l1) +
                        __builtin_popcountll(l2) + __builtin_popcountll(l3));
                    if (total >= next_checkpoint_row - data_rows) break;
                    data_rows += total;
                    if (l3) {
                        const unsigned b = 63u - static_cast<unsigned>(__builtin_clzll(l3));
                        last_rec_start = base + i + 192 + b + 1;
                        record_bytes = 63u - b;
                        last_checkpoint_is_cr = false;
                    } else if (l2) {
                        const unsigned b = 63u - static_cast<unsigned>(__builtin_clzll(l2));
                        last_rec_start = base + i + 128 + b + 1;
                        record_bytes = 127u - b;
                        last_checkpoint_is_cr = false;
                    } else if (l1) {
                        const unsigned b = 63u - static_cast<unsigned>(__builtin_clzll(l1));
                        last_rec_start = base + i + 64 + b + 1;
                        record_bytes = 191u - b;
                        last_checkpoint_is_cr = false;
                    } else if (l0) {
                        const unsigned b = 63u - static_cast<unsigned>(__builtin_clzll(l0));
                        last_rec_start = base + i + b + 1;
                        record_bytes = 255u - b;
                        last_checkpoint_is_cr = false;
                    } else {
                        record_bytes += 256;
                    }
                    const char last = p[255];
                    at_field_start = (last == ',' || last == '\n');
                    i += 256;
                }
                if (i + 64 > len) break;
            }
            if (after_closing_quote) {
                scan_scalar(data + i, 1, base + i);
                ++i;
                continue;
            }
            const char* p = data + i;
            const __m512i v = _mm512_loadu_si512(reinterpret_cast<const void*>(p));
            const std::uint64_t q_mask = static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v, v_q));
            if (record_bytes + 64 < csv_max_record_bytes) {
                if (!in_quote && q_mask == 0) {
                    std::uint64_t lf_mask = static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v, v_lf));
                    const std::uint64_t cr_mask = static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v, v_cr));
                    if (prev_cr) {
                        prev_cr = false;
                        if (lf_mask & 1ULL) {
                            absorb_cr_lf(base + i + 1);
                            lf_mask &= ~1ULL;
                        }
                    }
                    const std::uint64_t bare_cr = cr_mask & ~(lf_mask >> 1);
                    const std::uint64_t rec_ends = lf_mask | bare_cr;
                    if (rec_ends) {
                        emit_mask_ends(rec_ends, bare_cr, base + i);
                    } else {
                        record_bytes += 64;
                    }
                    prev_cr = (cr_mask >> 63) != 0;
                    const char last = p[63];
                    at_field_start = (last == ',' || last == '\n' || last == '\r');
                    i += 64;
                    continue;
                }
                const bool quote_at_63 = (q_mask >> 63) != 0;
                const std::uint64_t valid_bits = quote_at_63 ? 0x7fffffffffffffffULL : ~0ULL;
                const std::uint64_t qm = q_mask & valid_bits;
                const std::uint64_t prefix = static_cast<std::uint64_t>(
                    _mm_cvtsi128_si64(_mm_clmulepi64_si128(_mm_set_epi64x(0, static_cast<long long>(qm)), all_ones, 0)));
                const std::uint64_t in_q = (prefix ^ (in_quote ? ~0ULL : 0ULL)) & valid_bits;
                const std::uint64_t opening_q = qm & in_q;
                const std::uint64_t lf_mask = static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v, v_lf)) & valid_bits;
                const std::uint64_t cr_mask = static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v, v_cr)) & valid_bits;
                const std::uint64_t cm_mask = static_cast<std::uint64_t>(_mm512_cmpeq_epi8_mask(v, v_cm)) & valid_bits;
                const std::uint64_t outside = (~in_q) & valid_bits;
                const std::uint64_t delim_out = (cm_mask | lf_mask | cr_mask) & outside;
                const std::uint64_t valid_prev = ((delim_out | qm) << 1) | (at_field_start ? 1ULL : 0ULL);
                if ((opening_q & ~valid_prev) == 0) {
                    const unsigned last_idx = quote_at_63 ? 62u : 63u;
                    if (((qm >> last_idx) & 1ULL) == 0) {
                        std::uint64_t lf_out = lf_mask & outside;
                        const std::uint64_t cr_out = cr_mask & outside;
                        if (prev_cr) {
                            prev_cr = false;
                            if (lf_out & 1ULL) {
                                absorb_cr_lf(base + i + 1);
                                lf_out &= ~1ULL;
                            }
                        }
                        const std::uint64_t bare_cr = cr_out & ~(lf_out >> 1);
                        const std::uint64_t rec_ends = lf_out | bare_cr;
                        if (rec_ends) {
                            emit_mask_ends(rec_ends, bare_cr, base + i);
                            if (quote_at_63) --record_bytes;
                        } else {
                            record_bytes += last_idx + 1;
                        }
                        in_quote = ((in_q >> last_idx) & 1ULL) != 0;
                        prev_cr = ((cr_out >> last_idx) & 1ULL) != 0;
                        at_field_start = ((delim_out >> last_idx) & 1ULL) != 0;
                        i += last_idx + 1;
                        continue;
                    }
                }
            }
            scan_scalar(p, 64, base + i);
            i += 64;
        }
        if (i < len) scan_scalar(data + i, len - i, base + i);
    }
#endif
#endif

    void scan(const char* data, std::size_t len, Offset base, bool use_simd) {
        if (!use_simd) {
            scan_scalar(data, len, base);
            return;
        }
#ifdef SLATE_CSV_X86
#if defined(__GNUC__) || defined(__clang__)
        static const bool have_avx512 =
            __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("pclmul");
        if (have_avx512) {
            scan_avx512_clmul(data, len, base);
            return;
        }
        static const bool have_avx2_clmul =
            __builtin_cpu_supports("avx2") && __builtin_cpu_supports("pclmul");
        if (have_avx2_clmul) {
            scan_avx2_clmul(data, len, base);
            return;
        }
#endif
        scan_sse2(data, len, base);
#else
        scan_scalar(data, len, base);
#endif
    }
};

// Advance one record forward starting from `offset` without building cell vectors (used for fast seeking).
Offset next_record_offset(std::string_view buf, std::size_t pos) {
    const std::size_t limit = std::min(buf.size(), pos + csv_max_record_bytes);
    const char* data = buf.data();
    bool in_quote = false;
    bool at_field_start = true;
    while (pos < limit) {
        const char c = data[pos];
        if (in_quote) {
            const char* q = static_cast<const char*>(std::memchr(data + pos, '"', limit - pos));
            if (!q) return limit;
            pos = static_cast<std::size_t>(q - data) + 1;
            if (pos < limit && data[pos] == '"') {
                ++pos;
                continue;
            }
            in_quote = false;
            continue;
        }
        if (c == '"' && at_field_start) {
            in_quote = true;
            at_field_start = false;
            ++pos;
            continue;
        }
        if (c == '\n') return pos + 1;
        if (c == '\r') {
            ++pos;
            if (pos < buf.size() && data[pos] == '\n') ++pos;
            return pos;
        }
        if (c == ',') {
            at_field_start = true;
            ++pos;
            continue;
        }
        at_field_start = false;
        ++pos;
    }
    return pos;
}

// Find a local record boundary at or before `byte_offset` in an unindexed region of a huge file.
Offset find_unindexed_record_start(const Document& doc, Offset data_offset, Offset byte_offset) {
    if (byte_offset <= data_offset) return data_offset;
    const Offset search_bytes = std::min<Offset>(byte_offset - data_offset, 64 * 1024);
    const Offset window_start = byte_offset - search_bytes;
    const auto sample = doc.read(window_start, static_cast<std::size_t>(search_bytes));
    if (sample.empty()) return data_offset;
    // Prefer the nearest line break before byte_offset.
    for (std::size_t i = sample.size(); i > 0; --i) {
        const char c = sample[i - 1];
        if (c == '\n') return window_start + i;
        if (c == '\r') return window_start + i;
    }
    if (window_start == data_offset) return data_offset;
    // Extremely long line without newline in 64 KiB: align to a UTF-8 lead byte.
    std::size_t p = sample.size();
    while (p > 0 && sample.size() - p < 3 && (static_cast<unsigned char>(sample[p - 1]) & 0xc0) == 0x80) --p;
    return window_start + p;
}

} // namespace

void CsvRowBuffer::clear() {
    window_origin = 0;
    raw.clear();
    arena.clear();
    cells.clear();
    rows.clear();
}

std::string_view CsvRowBuffer::text(const CsvCell& cell) const {
    if (cell.flags & CsvCellInArena) {
        return std::string_view(arena).substr(cell.offset, cell.length);
    }
    return std::string_view(raw).substr(cell.offset, cell.length);
}

std::string_view CsvRowBuffer::cell_text(const CsvRow& row, std::uint32_t col) const {
    if (col >= row.cell_count) return {};
    return text(cells[row.cell_begin + col]);
}

CsvIndex csv_probe(const Document& doc,
                   std::vector<std::string>* sample_widest,
                   std::size_t sample_row_limit) {
    CsvIndex index;
    index.file_size = doc.size();
    if (sample_widest) sample_widest->clear();
    if (index.file_size == 0) {
        index.complete = true;
        return index;
    }

    CsvRowBuffer buf;
    const std::size_t initial_read = static_cast<std::size_t>(std::min<Offset>(index.file_size, probe_bytes));
    buf.raw.resize(initial_read);
    const std::size_t got = doc.read_into(0, buf.raw.data(), initial_read);
    buf.raw.resize(got);

    std::size_t pos = 0;
    if (buf.raw.size() >= 3 &&
        static_cast<unsigned char>(buf.raw[0]) == 0xef &&
        static_cast<unsigned char>(buf.raw[1]) == 0xbb &&
        static_cast<unsigned char>(buf.raw[2]) == 0xbf) {
        pos = 3;
        index.header_offset = 3;
    }
    if (pos >= buf.raw.size()) {
        index.data_offset = pos;
        index.indexed_bytes = pos;
        index.complete = true;
        return index;
    }

    // If the header row might span beyond 64 KiB, expand buffer up to csv_max_record_bytes.
    if (index.file_size > buf.raw.size() && buf.raw.find('\n', pos) == std::string::npos &&
        buf.raw.find('\r', pos) == std::string::npos) {
        const std::size_t expanded = static_cast<std::size_t>(std::min<Offset>(index.file_size, csv_max_record_bytes + 4));
        buf.raw.resize(expanded);
        buf.raw.resize(doc.read_into(0, buf.raw.data(), expanded));
    }

    pos = parse_single_record(buf.raw, 0, index.file_size, pos, 0, buf);
    index.has_header = true;
    index.data_offset = pos;
    const auto& header = buf.rows.front();
    index.columns.resize(header.cell_count);
    if (sample_widest) sample_widest->resize(header.cell_count);
    for (std::uint32_t c = 0; c < header.cell_count; ++c) {
        const auto txt = buf.cell_text(header, c);
        index.columns[c].name.assign(txt.data(), txt.size());
        index.columns[c].sample_max_bytes = static_cast<std::uint32_t>(txt.size());
        if (sample_widest) (*sample_widest)[c] = index.columns[c].name;
    }

    // Track per-column numeric counts over sample rows.
    std::vector<std::uint32_t> non_empty(index.columns.size(), 0);
    std::vector<std::uint32_t> numeric_hits(index.columns.size(), 0);

    // Parse sample rows from the already-read initial buffer.
    // Only stop early if we might be mid-record at the end of a partial buffer.
    const bool whole_file_in_buf = (buf.raw.size() == index.file_size);
    std::size_t sampled = 0;
    Offset data_row = 0;
    index.checkpoints.push_back({index.data_offset, 0});

    std::size_t safe_end = buf.raw.size();
    if (!whole_file_in_buf && safe_end > 0) {
        // Leave the trailing incomplete line for full indexing.
        const auto last_lf = buf.raw.rfind('\n');
        const auto last_cr = buf.raw.rfind('\r');
        std::size_t cut = std::string::npos;
        if (last_lf != std::string::npos) cut = last_lf + 1;
        if (last_cr != std::string::npos && last_cr + 1 < buf.raw.size() &&
            (cut == std::string::npos || last_cr + 1 > cut)) {
            cut = last_cr + 1;
        }
        safe_end = (cut != std::string::npos && cut >= pos) ? cut : pos;
    }

    while (pos < safe_end && (whole_file_in_buf || sampled < sample_row_limit)) {
        const std::size_t next_pos = parse_single_record(buf.raw, 0, index.file_size, pos, data_row, buf);
        const auto& row = buf.rows.back();
        // If we are not at EOF and the last parsed record consumed right up to buf.raw.size() without a newline
        // (e.g., multiline quoted record spanning past the initial 64 KiB read), stop before it.
        if (!whole_file_in_buf && next_pos > safe_end) {
            buf.rows.pop_back();
            break;
        }
        if (sampled < sample_row_limit) {
            if (row.cell_count > index.columns.size()) {
                const auto old_n = index.columns.size();
                index.columns.resize(row.cell_count);
                non_empty.resize(row.cell_count, 0);
                numeric_hits.resize(row.cell_count, 0);
                if (sample_widest) sample_widest->resize(row.cell_count);
                for (std::size_t c = old_n; c < row.cell_count; ++c) {
                    index.columns[c].name = "Column " + std::to_string(c + 1);
                    index.columns[c].sample_max_bytes = static_cast<std::uint32_t>(index.columns[c].name.size());
                    if (sample_widest) (*sample_widest)[c] = index.columns[c].name;
                }
            }
            for (std::uint32_t c = 0; c < row.cell_count; ++c) {
                const auto txt = buf.cell_text(row, c);
                if (!txt.empty()) {
                    ++non_empty[c];
                    if (looks_numeric(txt)) ++numeric_hits[c];
                    const std::uint32_t capped = static_cast<std::uint32_t>(std::min<std::size_t>(txt.size(), 160));
                    if (capped > index.columns[c].sample_max_bytes) {
                        index.columns[c].sample_max_bytes = capped;
                        if (sample_widest) (*sample_widest)[c].assign(txt.data(), capped);
                    }
                }
            }
            ++sampled;
        }
        ++data_row;
        pos = next_pos;
        if (data_row % index.checkpoint_stride == 0 && pos < index.file_size) {
            index.checkpoints.push_back({pos, data_row});
        }
    }

    for (std::size_t c = 0; c < index.columns.size(); ++c) {
        index.columns[c].numeric = non_empty[c] >= 1 && numeric_hits[c] * 5 >= non_empty[c] * 4;
    }

    if (whole_file_in_buf) {
        index.indexed_bytes = index.file_size;
        index.indexed_rows = data_row;
        index.complete = true;
    } else {
        index.indexed_bytes = pos;
        index.indexed_rows = data_row;
        index.complete = false;
    }
    return index;
}

bool csv_build_index(const Document& doc,
                     CsvIndex& index,
                     const std::function<bool()>& cancelled,
                     Offset byte_limit,
                     bool use_simd) {
    if (index.complete || index.file_size <= index.data_offset) {
        index.complete = true;
        return true;
    }

    // Start cleanly from data_offset so quote parity and thinning are exact.
    index.checkpoints.clear();
    index.checkpoints.push_back({index.data_offset, 0});
    index.checkpoint_stride = 64;

    const Offset scan_end = std::min(index.file_size, index.data_offset + byte_limit);
    std::vector<char> chunk(index_chunk_bytes);

    IndexScannerState st;
    st.data_rows = 0;
    st.last_rec_start = index.data_offset;
    st.record_bytes = 0;
    st.stride = index.checkpoint_stride;
    st.next_checkpoint_row = st.stride;
    st.checkpoints = &index.checkpoints;

    Offset offset = index.data_offset;
    while (offset < scan_end) {
        if (cancelled && cancelled()) return false;
        const std::size_t wanted = static_cast<std::size_t>(std::min<Offset>(chunk.size(), scan_end - offset));
        const std::size_t got = doc.read_into(offset, chunk.data(), wanted);
        if (got == 0) break;
        st.scan(chunk.data(), got, offset, use_simd);
        offset += got;
    }

    const bool reached_eof = (offset >= index.file_size);
    if (reached_eof) {
        // If there are trailing bytes after the last newline, they form one final unterminated row.
        if (st.last_rec_start < index.file_size) {
            ++st.data_rows;
        }
        // Drop any checkpoint sitting at exact EOF (no row starts at EOF).
        while (index.checkpoints.size() > 1 && index.checkpoints.back().offset >= index.file_size) {
            index.checkpoints.pop_back();
        }
        index.indexed_bytes = index.file_size;
        index.indexed_rows = st.data_rows;
        index.checkpoint_stride = st.stride;
        index.complete = true;
    } else {
        // Stop cleanly at the start of the last complete record boundary we saw.
        while (index.checkpoints.size() > 1 && index.checkpoints.back().offset > st.last_rec_start) {
            index.checkpoints.pop_back();
        }
        index.indexed_bytes = st.last_rec_start;
        index.indexed_rows = st.data_rows;
        index.checkpoint_stride = st.stride;
        index.complete = false;
    }
    return true;
}

void csv_read_rows(const Document& doc,
                   Offset byte_offset,
                   std::size_t max_rows,
                   Offset row_number_hint,
                   CsvRowBuffer& out) {
    out.rows.clear();
    out.cells.clear();
    out.arena.clear();
    const Offset file_size = doc.size();
    if (byte_offset >= file_size || max_rows == 0) return;

    // Estimate read window size: most CSV rows are 32-512 bytes; start with 64 KiB
    // and only re-read if we run out of bytes before `max_rows` (rare wide/long rows).
    std::size_t window = std::max<std::size_t>(64 * 1024, max_rows * 256);
    window = std::min<std::size_t>(window, 512 * 1024);

    // Reuse existing `out.raw` if it already covers a substantial span starting at/before `byte_offset`!
    const bool cache_hit = !out.raw.empty() &&
                           byte_offset >= out.window_origin &&
                           byte_offset - out.window_origin < out.raw.size() &&
                           (out.window_origin + out.raw.size() == file_size ||
                            out.raw.size() - (byte_offset - out.window_origin) >= std::min<std::size_t>(16 * 1024, window / 2));

    if (!cache_hit) {
        out.window_origin = byte_offset;
        const std::size_t to_read = static_cast<std::size_t>(std::min<Offset>(file_size - byte_offset, window));
        out.raw.resize(to_read);
        out.raw.resize(doc.read_into(byte_offset, out.raw.data(), to_read));
    }

    std::size_t pos = static_cast<std::size_t>(byte_offset - out.window_origin);
    Offset cur_row = row_number_hint;

    while (out.rows.size() < max_rows) {
        if (out.window_origin + pos >= file_size) break;

        // If approaching the end of `out.raw` before EOF, check whether we have a complete record left.
        if (out.window_origin + out.raw.size() < file_size) {
            const std::size_t remaining = out.raw.size() - pos;
            const bool might_truncate = remaining < 1024 ||
                                        (std::memchr(out.raw.data() + pos, '\n', remaining) == nullptr &&
                                         std::memchr(out.raw.data() + pos, '\r', remaining) == nullptr);
            if (might_truncate && out.rows.size() < max_rows) {
                // Refill starting at current row's byte offset!
                // Wait: previously parsed rows hold offsets into `out.raw`!
                // So only refill if we haven't parsed any rows yet, OR grow by appending!
                const Offset tail_offset = out.window_origin + out.raw.size();
                if (out.raw.size() < 2 * 1024 * 1024 && tail_offset < file_size) {
                    const std::size_t grow = static_cast<std::size_t>(
                        std::min<Offset>(file_size - tail_offset, std::max<std::size_t>(64 * 1024, csv_max_record_bytes)));
                    const std::size_t old_size = out.raw.size();
                    out.raw.resize(old_size + grow);
                    const std::size_t got = doc.read_into(tail_offset, out.raw.data() + old_size, grow);
                    out.raw.resize(old_size + got);
                }
            }
        }

        const std::size_t next_pos = parse_single_record(out.raw, out.window_origin, file_size, pos, cur_row, out);
        if (next_pos <= pos) break;
        pos = next_pos;
        if (cur_row != csv_unknown_row) ++cur_row;
    }
}

Offset csv_offset_for_row(const Document& doc, const CsvIndex& index, Offset target_row) {
    if (index.checkpoints.empty() || target_row == 0) return index.data_offset;
    if (target_row >= index.indexed_rows) return index.indexed_bytes;

    auto it = std::upper_bound(index.checkpoints.begin(), index.checkpoints.end(), target_row,
                               [](Offset r, const CsvCheckpoint& cp) { return r < cp.data_row; });
    const auto& cp = (it == index.checkpoints.begin()) ? index.checkpoints.front() : *std::prev(it);
    if (cp.data_row == target_row) return cp.offset;

    Offset rows_to_skip = target_row - cp.data_row;
    Offset offset = cp.offset;
    const Offset limit = index.file_size;
    std::string buf;
    buf.reserve(64 * 1024);

    while (rows_to_skip > 0 && offset < limit) {
        const std::size_t chunk = static_cast<std::size_t>(std::min<Offset>(limit - offset, std::max<Offset>(64 * 1024, rows_to_skip * 256)));
        const std::size_t capped = std::min<std::size_t>(chunk, 512 * 1024);
        buf.resize(capped);
        const std::size_t got = doc.read_into(offset, buf.data(), capped);
        if (got == 0) break;
        buf.resize(got);

        std::size_t pos = 0;
        while (rows_to_skip > 0 && pos < buf.size()) {
            // If we might be at a partial line near chunk end (not EOF), refill from here.
            if (offset + buf.size() < limit &&
                std::memchr(buf.data() + pos, '\n', buf.size() - pos) == nullptr &&
                std::memchr(buf.data() + pos, '\r', buf.size() - pos) == nullptr &&
                pos > 0) {
                break;
            }
            const std::size_t next = static_cast<std::size_t>(next_record_offset(buf, pos));
            if (next <= pos) break;
            pos = next;
            --rows_to_skip;
        }
        offset += pos;
    }
    return std::min(offset, limit);
}

CsvLocation csv_locate_offset(const Document& doc, const CsvIndex& index, Offset byte_offset) {
    if (!index.has_header || index.file_size <= index.data_offset) {
        return {index.data_offset, 0};
    }
    if (byte_offset <= index.data_offset) {
        return {index.data_offset, 0};
    }
    byte_offset = std::min(byte_offset, index.file_size > 0 ? index.file_size - 1 : 0);

    if (byte_offset < index.indexed_bytes && !index.checkpoints.empty()) {
        auto it = std::upper_bound(index.checkpoints.begin(), index.checkpoints.end(), byte_offset,
                                   [](Offset off, const CsvCheckpoint& cp) { return off < cp.offset; });
        const auto& cp = (it == index.checkpoints.begin()) ? index.checkpoints.front() : *std::prev(it);
        Offset offset = cp.offset;
        Offset row = cp.data_row;
        const Offset span = std::min<Offset>(index.file_size - offset,
                                             std::max<Offset>(byte_offset - offset + 4096, 64 * 1024));
        const auto buf = doc.read(offset, static_cast<std::size_t>(std::min<Offset>(span, 1024 * 1024)));
        std::size_t pos = 0;
        while (offset + pos < index.file_size && pos < buf.size()) {
            const std::size_t next = static_cast<std::size_t>(next_record_offset(buf, pos));
            if (next <= pos) break;
            if (offset + next > byte_offset) {
                return {offset + pos, row};
            }
            pos = next;
            ++row;
        }
        return {offset + pos, row};
    }

    return {find_unindexed_record_start(doc, index.data_offset, byte_offset), csv_unknown_row};
}

CsvLocation csv_step_rows(const Document& doc,
                          const CsvIndex& index,
                          Offset current_offset,
                          Offset current_row,
                          std::int64_t delta) {
    if (delta == 0) return {current_offset, current_row};
    if (index.file_size <= index.data_offset) return {index.data_offset, 0};

    // Fast exact path when in the indexed region.
    if (current_row != csv_unknown_row) {
        if (delta < 0) {
            const Offset back = static_cast<Offset>(-delta);
            const Offset target = back >= current_row ? 0 : current_row - back;
            if (target < index.indexed_rows) {
                return {csv_offset_for_row(doc, index, target), target};
            }
        } else {
            const Offset target = current_row + static_cast<Offset>(delta);
            if (target < index.indexed_rows) {
                return {csv_offset_for_row(doc, index, target), target};
            }
            if (index.complete) {
                const Offset last = index.indexed_rows > 0 ? index.indexed_rows - 1 : 0;
                return {csv_offset_for_row(doc, index, last), last};
            }
        }
    }

    // Forward stepping in unindexed region (or past indexed_rows).
    if (delta > 0) {
        Offset offset = std::max(current_offset, index.data_offset);
        Offset row = current_row;
        std::int64_t remaining = delta;
        std::string buf;
        while (remaining > 0 && offset < index.file_size) {
            const std::size_t wanted = static_cast<std::size_t>(
                std::min<Offset>(index.file_size - offset, std::max<Offset>(64 * 1024, static_cast<Offset>(remaining) * 256)));
            const std::size_t capped = std::min<std::size_t>(wanted, 512 * 1024);
            buf.resize(capped);
            const std::size_t got = doc.read_into(offset, buf.data(), capped);
            if (got == 0) break;
            buf.resize(got);
            std::size_t pos = 0;
            while (remaining > 0 && pos < buf.size()) {
                if (offset + buf.size() < index.file_size &&
                    std::memchr(buf.data() + pos, '\n', buf.size() - pos) == nullptr &&
                    std::memchr(buf.data() + pos, '\r', buf.size() - pos) == nullptr &&
                    pos > 0) {
                    break;
                }
                const std::size_t next = static_cast<std::size_t>(next_record_offset(buf, pos));
                if (next <= pos || offset + next >= index.file_size) {
                    // Stay on last valid row instead of stepping past EOF.
                    return {offset + pos, row};
                }
                pos = next;
                if (row != csv_unknown_row) ++row;
                --remaining;
            }
            offset += pos;
        }
        return {offset, row};
    }

    // Backward stepping in unindexed region (5+ GiB file).
    Offset offset = current_offset;
    Offset row = current_row;
    std::int64_t remaining = -delta;
    while (remaining > 0 && offset > index.data_offset) {
        if (offset <= index.indexed_bytes && !index.checkpoints.empty()) {
            const auto loc = csv_locate_offset(doc, index, offset);
            if (loc.data_row != csv_unknown_row) {
                const Offset back = static_cast<Offset>(remaining);
                const Offset target = back >= loc.data_row ? 0 : loc.data_row - back;
                return {csv_offset_for_row(doc, index, target), target};
            }
        }
        const Offset back_window = std::min<Offset>(offset - index.data_offset,
                                                    std::max<Offset>(32 * 1024, static_cast<Offset>(remaining) * 512));
        const Offset win_start = offset - back_window;
        const auto sample = doc.read(win_start, static_cast<std::size_t>(std::min<Offset>(back_window, 256 * 1024)));
        if (sample.empty()) break;

        // Walk backwards across line endings inside `sample`.
        std::size_t p = sample.size();
        // Skip line terminator right before `offset` (belongs to the row ending at `offset`).
        if (p > 0 && sample[p - 1] == '\n') {
            --p;
            if (p > 0 && sample[p - 1] == '\r') --p;
        } else if (p > 0 && sample[p - 1] == '\r') {
            --p;
        }
        bool stepped = false;
        while (remaining > 0 && p > 0) {
            // Find the start of the line ending at p.
            std::size_t nl = p;
            while (nl > 0 && sample[nl - 1] != '\n' && sample[nl - 1] != '\r') --nl;
            if (nl == 0 && win_start > index.data_offset) {
                // Reached start of sample without a newline: step to window boundary and continue.
                offset = win_start;
                stepped = true;
                break;
            }
            offset = win_start + nl;
            if (row != csv_unknown_row && row > 0) --row;
            --remaining;
            stepped = true;
            if (nl == 0) break;
            p = nl;
            if (p > 0 && sample[p - 1] == '\n') {
                --p;
                if (p > 0 && sample[p - 1] == '\r') --p;
            } else if (p > 0 && sample[p - 1] == '\r') {
                --p;
            }
        }
        if (!stepped) break;
    }
    if (offset <= index.data_offset) return {index.data_offset, 0};
    return {offset, row};
}

bool csv_format_display_cell(std::string_view raw_text, std::uint8_t flags, std::string& out) {
    if ((flags & CsvCellNonAscii) == 0 && raw_text.size() <= 512) {
        return false; // Already pure printable ASCII, zero-copy fast path!
    }
    out.clear();
    const std::size_t max_len = std::min<std::size_t>(raw_text.size(), 512);
    out.reserve(max_len + 8);
    for (std::size_t i = 0; i < max_len;) {
        const unsigned char c = static_cast<unsigned char>(raw_text[i]);
        if (c >= 0x20 && c < 0x7f) {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        if (c == '\r') {
            if (i + 1 < max_len && raw_text[i + 1] == '\n') ++i;
            out += " ↵ ";
            ++i;
            continue;
        }
        if (c == '\n') {
            out += " ↵ ";
            ++i;
            continue;
        }
        if (c == '\t') {
            out.push_back(' ');
            ++i;
            continue;
        }
        if (c < 0x20 || c == 0x7f) {
            out += "\xef\xbf\xbd"; // U+FFFD
            ++i;
            continue;
        }
        // Validate UTF-8 multibyte sequence.
        std::size_t seq = 0;
        if ((c & 0xe0) == 0xc0 && i + 1 < raw_text.size() &&
            (static_cast<unsigned char>(raw_text[i + 1]) & 0xc0) == 0x80 && c >= 0xc2) {
            seq = 2;
        } else if ((c & 0xf0) == 0xe0 && i + 2 < raw_text.size() &&
                   (static_cast<unsigned char>(raw_text[i + 1]) & 0xc0) == 0x80 &&
                   (static_cast<unsigned char>(raw_text[i + 2]) & 0xc0) == 0x80) {
            const unsigned char b1 = static_cast<unsigned char>(raw_text[i + 1]);
            const bool valid = !((c == 0xe0 && b1 < 0xa0) || (c == 0xed && b1 >= 0xa0));
            if (valid) seq = 3;
        } else if ((c & 0xf8) == 0xf0 && i + 3 < raw_text.size() &&
                   (static_cast<unsigned char>(raw_text[i + 1]) & 0xc0) == 0x80 &&
                   (static_cast<unsigned char>(raw_text[i + 2]) & 0xc0) == 0x80 &&
                   (static_cast<unsigned char>(raw_text[i + 3]) & 0xc0) == 0x80) {
            const unsigned char b1 = static_cast<unsigned char>(raw_text[i + 1]);
            const bool valid = !((c == 0xf0 && b1 < 0x90) || (c == 0xf4 && b1 >= 0x90) || c > 0xf4);
            if (valid) seq = 4;
        }
        if (seq > 0) {
            out.append(raw_text.data() + i, seq);
            i += seq;
        } else {
            out += "\xef\xbf\xbd";
            ++i;
        }
    }
    if (raw_text.size() > max_len) out += "\xe2\x80\xa6"; // …
    return true;
}

std::string csv_extract_tsv(const Document& doc,
                            const CsvIndex& index,
                            Offset first_row_offset,
                            Offset row_count,
                            std::uint32_t col_begin,
                            std::uint32_t col_end,
                            bool include_header,
                            std::size_t max_bytes) {
    if (col_begin > col_end) return {};
    std::string result;
    const bool single_cell = !include_header && row_count == 1 && col_begin == col_end;

    auto append_checked = [&](std::string_view s) {
        if (result.size() + s.size() > max_bytes) {
            throw std::runtime_error("Select up to 16 MiB at a time to copy to the clipboard.");
        }
        result.append(s.data(), s.size());
    };

    auto append_cell = [&](std::string_view cell) {
        if (single_cell) {
            append_checked(cell);
            return;
        }
        // In multi-cell TSV, quote fields containing tab, newline, or quote so spreadsheets round-trip cleanly.
        const bool needs_quote = cell.find_first_of("\t\r\n\"") != std::string_view::npos;
        if (!needs_quote) {
            append_checked(cell);
            return;
        }
        append_checked("\"");
        for (char c : cell) {
            if (c == '"') append_checked("\"\"");
            else append_checked({&c, 1});
        }
        append_checked("\"");
    };

    if (include_header && index.has_header) {
        for (std::uint32_t c = col_begin; c <= col_end; ++c) {
            if (c > col_begin) append_checked("\t");
            if (c < index.columns.size()) append_cell(index.columns[c].name);
        }
        if (row_count > 0) append_checked("\n");
    }

    CsvRowBuffer buf;
    Offset offset = first_row_offset;
    Offset remaining = row_count;
    bool first_out = true;
    while (remaining > 0 && offset < doc.size()) {
        const std::size_t batch = static_cast<std::size_t>(std::min<Offset>(remaining, 256));
        csv_read_rows(doc, offset, batch, csv_unknown_row, buf);
        if (buf.rows.empty()) break;
        for (const auto& row : buf.rows) {
            if (!first_out) append_checked("\n");
            first_out = false;
            for (std::uint32_t c = col_begin; c <= col_end; ++c) {
                if (c > col_begin) append_checked("\t");
                append_cell(buf.cell_text(row, c));
            }
            offset = row.byte_next;
            --remaining;
            if (remaining == 0) break;
        }
    }
    return result;
}

} // namespace slate
