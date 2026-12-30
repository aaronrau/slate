#include "csv_model.hpp"
#include "slate_document.h"

#include <jni.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

const slate::Document& slate_document_core(const SlateDocument* doc);

namespace {

struct CsvSession {
    slate::Document doc;
    std::mutex index_mutex;
    slate::CsvIndex index;
    std::vector<std::string> sample_widest;
    std::mutex read_mutex;
    slate::CsvRowBuffer buffer;
    std::string formatted;
    std::atomic<bool> cancel{false};
};

CsvSession* session_of(jlong handle) {
    return reinterpret_cast<CsvSession*>(handle);
}

void throw_error(JNIEnv* env, const char* message) {
    env->ThrowNew(env->FindClass("java/lang/IllegalStateException"), message ? message : "CSV operation failed");
}

// Convert arbitrary UTF-8 (including 4-byte emoji and invalid byte sequences) into
// UTF-16 jchars for JNI NewString, avoiding NewStringUTF's Modified-UTF-8 crash hazard.
jstring to_jstring(JNIEnv* env, std::string_view utf8) {
    const auto* data = reinterpret_cast<const std::uint8_t*>(utf8.data());
    const std::size_t n = utf8.size();
    jchar stack_buf[256];
    if (n <= 256) {
        bool ascii = true;
        for (std::size_t i = 0; i < n; ++i) {
            if (data[i] >= 0x80) { ascii = false; break; }
            stack_buf[i] = data[i];
        }
        if (ascii) return env->NewString(stack_buf, static_cast<jsize>(n));
    }
    std::vector<jchar> out;
    out.reserve(n);
    std::size_t i = 0;
    while (i < n) {
        const std::uint8_t b0 = data[i];
        if (b0 < 0x80) {
            out.push_back(b0);
            ++i;
            continue;
        }
        std::uint32_t cp = 0xFFFD;
        if ((b0 & 0xE0) == 0xC0 && i + 1 < n) {
            const std::uint8_t b1 = data[i + 1];
            if ((b1 & 0xC0) == 0x80) {
                const std::uint32_t v = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
                if (v >= 0x80) { cp = v; i += 2; } else { ++i; }
            } else { ++i; }
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < n) {
            const std::uint8_t b1 = data[i + 1], b2 = data[i + 2];
            if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
                const std::uint32_t v = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
                if (v >= 0x800 && !(v >= 0xD800 && v <= 0xDFFF)) { cp = v; i += 3; } else { ++i; }
            } else { ++i; }
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < n) {
            const std::uint8_t b1 = data[i + 1], b2 = data[i + 2], b3 = data[i + 3];
            if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
                const std::uint32_t v = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) |
                                        ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
                if (v >= 0x10000 && v <= 0x10FFFF) { cp = v; i += 4; } else { ++i; }
            } else { ++i; }
        } else {
            ++i;
        }
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<jchar>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<jchar>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<jchar>(0xDC00 + (cp & 0x3FF)));
        }
    }
    return env->NewString(out.data(), static_cast<jsize>(out.size()));
}

jlongArray make_location(JNIEnv* env, const slate::CsvLocation& loc) {
    jlongArray arr = env->NewLongArray(2);
    if (!arr) return nullptr;
    const jlong vals[2] = {
        static_cast<jlong>(loc.row_offset),
        loc.data_row == slate::csv_unknown_row ? -1LL : static_cast<jlong>(loc.data_row)
    };
    env->SetLongArrayRegion(arr, 0, 2, vals);
    return arr;
}

} // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_org_slate_editor_NativeCsv_create(JNIEnv* env, jclass, jlong docHandle) {
    try {
        auto* raw = reinterpret_cast<const SlateDocument*>(docHandle);
        auto session = std::make_unique<CsvSession>();
        session->doc = slate_document_core(raw).snapshot();
        session->index = slate::csv_probe(session->doc, &session->sample_widest, 256);
        return reinterpret_cast<jlong>(session.release());
    } catch (const std::exception& e) {
        throw_error(env, e.what());
        return 0;
    }
}

extern "C" JNIEXPORT void JNICALL
Java_org_slate_editor_NativeCsv_destroy(JNIEnv*, jclass, jlong handle) {
    delete session_of(handle);
}

extern "C" JNIEXPORT void JNICALL
Java_org_slate_editor_NativeCsv_cancelIndex(JNIEnv*, jclass, jlong handle) {
    if (auto* s = session_of(handle)) s->cancel.store(true, std::memory_order_relaxed);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_slate_editor_NativeCsv_buildIndex(JNIEnv* env, jclass, jlong handle) {
    auto* s = session_of(handle);
    if (!s) return JNI_FALSE;
    try {
        slate::CsvIndex copy;
        {
            std::lock_guard lock(s->index_mutex);
            if (s->index.complete) return JNI_TRUE;
            copy = s->index;
        }
        auto cancelled = [s] { return s->cancel.load(std::memory_order_relaxed); };
        const bool ok = slate::csv_build_index(s->doc, copy, cancelled);
        if (!ok || cancelled()) return JNI_FALSE;
        {
            std::lock_guard lock(s->index_mutex);
            s->index = std::move(copy);
        }
        return JNI_TRUE;
    } catch (const std::exception& e) {
        throw_error(env, e.what());
        return JNI_FALSE;
    }
}

extern "C" JNIEXPORT jlongArray JNICALL
Java_org_slate_editor_NativeCsv_stats(JNIEnv* env, jclass, jlong handle) {
    auto* s = session_of(handle);
    if (!s) return nullptr;
    jlong vals[6];
    {
        std::lock_guard lock(s->index_mutex);
        vals[0] = static_cast<jlong>(s->index.file_size);
        vals[1] = static_cast<jlong>(s->index.data_offset);
        vals[2] = static_cast<jlong>(s->index.indexed_rows);
        vals[3] = static_cast<jlong>(s->index.indexed_bytes);
        vals[4] = s->index.complete ? 1 : 0;
        vals[5] = s->index.has_header ? 1 : 0;
    }
    jlongArray arr = env->NewLongArray(6);
    if (arr) env->SetLongArrayRegion(arr, 0, 6, vals);
    return arr;
}

extern "C" JNIEXPORT jobjectArray JNICALL
Java_org_slate_editor_NativeCsv_columnNames(JNIEnv* env, jclass, jlong handle) {
    auto* s = session_of(handle);
    if (!s) return nullptr;
    std::lock_guard lock(s->index_mutex);
    const jsize n = static_cast<jsize>(s->index.columns.size());
    jclass str_cls = env->FindClass("java/lang/String");
    jobjectArray arr = env->NewObjectArray(n, str_cls, nullptr);
    if (!arr) return nullptr;
    for (jsize i = 0; i < n; ++i) {
        jstring str = to_jstring(env, s->index.columns[i].name);
        env->SetObjectArrayElement(arr, i, str);
        env->DeleteLocalRef(str);
    }
    return arr;
}

extern "C" JNIEXPORT jbooleanArray JNICALL
Java_org_slate_editor_NativeCsv_columnNumeric(JNIEnv* env, jclass, jlong handle) {
    auto* s = session_of(handle);
    if (!s) return nullptr;
    std::lock_guard lock(s->index_mutex);
    const jsize n = static_cast<jsize>(s->index.columns.size());
    jbooleanArray arr = env->NewBooleanArray(n);
    if (!arr) return nullptr;
    std::vector<jboolean> flags(n);
    for (jsize i = 0; i < n; ++i) flags[i] = s->index.columns[i].numeric ? JNI_TRUE : JNI_FALSE;
    if (n > 0) env->SetBooleanArrayRegion(arr, 0, n, flags.data());
    return arr;
}

extern "C" JNIEXPORT jobjectArray JNICALL
Java_org_slate_editor_NativeCsv_sampleWidest(JNIEnv* env, jclass, jlong handle) {
    auto* s = session_of(handle);
    if (!s) return nullptr;
    const jsize n = static_cast<jsize>(s->sample_widest.size());
    jclass str_cls = env->FindClass("java/lang/String");
    jobjectArray arr = env->NewObjectArray(n, str_cls, nullptr);
    if (!arr) return nullptr;
    for (jsize i = 0; i < n; ++i) {
        jstring str = to_jstring(env, s->sample_widest[i]);
        env->SetObjectArrayElement(arr, i, str);
        env->DeleteLocalRef(str);
    }
    return arr;
}

extern "C" JNIEXPORT jlong JNICALL
Java_org_slate_editor_NativeCsv_offsetForRow(JNIEnv* env, jclass, jlong handle, jlong targetRow) {
    auto* s = session_of(handle);
    if (!s || targetRow < 0) return 0;
    try {
        std::lock_guard lock(s->index_mutex);
        return static_cast<jlong>(slate::csv_offset_for_row(s->doc, s->index, static_cast<std::uint64_t>(targetRow)));
    } catch (const std::exception& e) {
        throw_error(env, e.what());
        return 0;
    }
}

extern "C" JNIEXPORT jlongArray JNICALL
Java_org_slate_editor_NativeCsv_locateOffset(JNIEnv* env, jclass, jlong handle, jlong byteOffset) {
    auto* s = session_of(handle);
    if (!s) return nullptr;
    try {
        std::lock_guard lock(s->index_mutex);
        const auto clamped = byteOffset < 0 ? 0ULL : static_cast<std::uint64_t>(byteOffset);
        return make_location(env, slate::csv_locate_offset(s->doc, s->index, clamped));
    } catch (const std::exception& e) {
        throw_error(env, e.what());
        return nullptr;
    }
}

extern "C" JNIEXPORT jlongArray JNICALL
Java_org_slate_editor_NativeCsv_stepRows(JNIEnv* env, jclass, jlong handle,
                                         jlong currentOffset, jlong currentRow, jlong delta) {
    auto* s = session_of(handle);
    if (!s) return nullptr;
    try {
        std::lock_guard lock(s->index_mutex);
        const auto off = currentOffset < 0 ? 0ULL : static_cast<std::uint64_t>(currentOffset);
        const auto row = currentRow < 0 ? slate::csv_unknown_row : static_cast<std::uint64_t>(currentRow);
        return make_location(env, slate::csv_step_rows(s->doc, s->index, off, row, static_cast<std::int64_t>(delta)));
    } catch (const std::exception& e) {
        throw_error(env, e.what());
        return nullptr;
    }
}

extern "C" JNIEXPORT jobjectArray JNICALL
Java_org_slate_editor_NativeCsv_readRows(JNIEnv* env, jclass, jlong handle,
                                         jlong byteOffset, jint maxRows, jlong rowHint,
                                         jint colBegin, jint colEnd) {
    auto* s = session_of(handle);
    if (!s) return nullptr;
    try {
        std::lock_guard lock(s->read_mutex);
        const auto off = byteOffset < 0 ? 0ULL : static_cast<std::uint64_t>(byteOffset);
        const auto hint = rowHint < 0 ? slate::csv_unknown_row : static_cast<std::uint64_t>(rowHint);
        const std::size_t limit = maxRows > 0 ? static_cast<std::size_t>(maxRows) : 0;
        slate::csv_read_rows(s->doc, off, limit, hint, s->buffer);

        const jsize row_count = static_cast<jsize>(s->buffer.rows.size());
        const int c0 = std::max(0, static_cast<int>(colBegin));
        const int c1 = std::max(c0, static_cast<int>(colEnd));
        const int vis_cols = c1 - c0;

        jlongArray starts = env->NewLongArray(row_count);
        jlongArray nexts = env->NewLongArray(row_count);
        jlongArray numbers = env->NewLongArray(row_count);
        jclass str_cls = env->FindClass("java/lang/String");
        jobjectArray cells = env->NewObjectArray(row_count * vis_cols, str_cls, nullptr);
        if (!starts || !nexts || !numbers || !cells) return nullptr;

        std::vector<jlong> s_vals(row_count), n_vals(row_count), r_vals(row_count);
        for (jsize r = 0; r < row_count; ++r) {
            const auto& row = s->buffer.rows[r];
            s_vals[r] = static_cast<jlong>(row.byte_start);
            n_vals[r] = static_cast<jlong>(row.byte_next);
            r_vals[r] = row.row_number == slate::csv_unknown_row ? -1LL : static_cast<jlong>(row.row_number);
            for (int c = 0; c < vis_cols; ++c) {
                const std::uint32_t col = static_cast<std::uint32_t>(c0 + c);
                if (col < row.cell_count) {
                    const auto& cell = s->buffer.cells[row.cell_begin + col];
                    const std::string_view raw = s->buffer.text(cell);
                    std::string_view display = raw;
                    if (slate::csv_format_display_cell(raw, cell.flags, s->formatted)) {
                        display = s->formatted;
                    }
                    if (!display.empty()) {
                        jstring str = to_jstring(env, display);
                        env->SetObjectArrayElement(cells, r * vis_cols + c, str);
                        env->DeleteLocalRef(str);
                    }
                }
            }
        }
        if (row_count > 0) {
            env->SetLongArrayRegion(starts, 0, row_count, s_vals.data());
            env->SetLongArrayRegion(nexts, 0, row_count, n_vals.data());
            env->SetLongArrayRegion(numbers, 0, row_count, r_vals.data());
        }

        jclass obj_cls = env->FindClass("java/lang/Object");
        jobjectArray result = env->NewObjectArray(4, obj_cls, nullptr);
        if (!result) return nullptr;
        env->SetObjectArrayElement(result, 0, starts);
        env->SetObjectArrayElement(result, 1, nexts);
        env->SetObjectArrayElement(result, 2, numbers);
        env->SetObjectArrayElement(result, 3, cells);
        return result;
    } catch (const std::exception& e) {
        throw_error(env, e.what());
        return nullptr;
    }
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_slate_editor_NativeCsv_extractTsv(JNIEnv* env, jclass, jlong handle,
                                           jlong firstRowOffset, jlong rowCount,
                                           jint colBegin, jint colEnd,
                                           jboolean includeHeader, jint maxBytes) {
    auto* s = session_of(handle);
    if (!s) return to_jstring(env, {});
    try {
        std::lock_guard lock(s->index_mutex);
        const std::string out = slate::csv_extract_tsv(
            s->doc, s->index,
            firstRowOffset < 0 ? 0ULL : static_cast<std::uint64_t>(firstRowOffset),
            rowCount < 0 ? 0ULL : static_cast<std::uint64_t>(rowCount),
            colBegin < 0 ? 0u : static_cast<std::uint32_t>(colBegin),
            colEnd < 0 ? 0u : static_cast<std::uint32_t>(colEnd),
            includeHeader == JNI_TRUE,
            maxBytes > 0 ? static_cast<std::size_t>(maxBytes) : static_cast<std::size_t>(256 * 1024));
        return to_jstring(env, out);
    } catch (const std::exception& e) {
        throw_error(env, e.what());
        return nullptr;
    }
}
