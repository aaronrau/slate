#include "markdown_model.hpp"

// MD4C v0.6.0, https://github.com/mity/md4c/tree/7fc1815a5eeba2af7d6120a76202bf59f3b6e6e4
#include "md4c.h"
extern "C" {
#include "entity.h"
}
#include <glib.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace slate {
namespace {

std::uint32_t offset(std::size_t n) {
    if (n > UINT32_MAX) throw std::length_error("Markdown preview exceeds the parser's size limit");
    return static_cast<std::uint32_t>(n);
}

inline std::size_t ascii_prefix(std::string_view text) noexcept {
    const auto* p = reinterpret_cast<const unsigned char*>(text.data());
    std::size_t i = 0, n = text.size();
    while (i + 8 <= n) {
        std::uint64_t word;
        std::memcpy(&word, p + i, 8);
        if (word & 0x8080808080808080ULL) break;
        i += 8;
    }
    while (i < n && !(p[i] & 0x80u)) ++i;
    return i;
}

void append_utf8(std::string& out, std::string_view text) {
    if (text.empty()) return;
    const auto ascii = ascii_prefix(text);
    if (ascii == text.size() ||
        g_utf8_validate(text.data() + ascii, static_cast<gssize>(text.size() - ascii), nullptr)) {
        out.append(text);
        return;
    }
    out.append(text.data(), ascii);
    std::unique_ptr<gchar, decltype(&g_free)> repaired(
        g_utf8_make_valid(text.data() + ascii, static_cast<gssize>(text.size() - ascii)), &g_free);
    out.append(repaired.get());
}

void append_scalar(std::string& out, unsigned value) {
    char bytes[6];
    if (value == 0 || !g_unichar_validate(value)) value = 0xfffd;
    out.append(bytes, g_unichar_to_utf8(value, bytes));
}

void append_text(std::string& out, MD_TEXTTYPE type, std::string_view text) {
    switch (type) {
    case MD_TEXT_NULLCHAR: out.append("�"); return;
    case MD_TEXT_BR: out.push_back('\n'); return;
    case MD_TEXT_SOFTBR: out.push_back(' '); return;
    case MD_TEXT_ENTITY:
        // MD4C has already validated the syntax, including the final semicolon.
        if (text[1] == '#') {
            const bool hex = text[2] == 'x' || text[2] == 'X';
            unsigned value = 0;
            std::from_chars(text.data() + (hex ? 3 : 2), text.data() + text.size() - 1,
                            value, hex ? 16 : 10);
            append_scalar(out, value);
        } else if (const auto* entity = entity_lookup(text.data(), text.size())) {
            append_scalar(out, entity->codepoints[0]);
            if (entity->codepoints[1]) append_scalar(out, entity->codepoints[1]);
        } else {
            out.append(text);
        }
        return;
    default: append_utf8(out, text); return;
    }
}

std::string attribute(const MD_ATTRIBUTE& attr) {
    std::string result;
    for (unsigned i = 0, pos = 0; pos < attr.size; ++i) {
        auto next = attr.substr_offsets[i + 1];
        append_text(result, attr.substr_types[i], {attr.text + pos, next - pos});
        pos = next;
    }
    return result;
}

struct List {
    char delimiter = 0; // Zero for unordered lists.
    unsigned next = 0;
};

struct Inline {
    unsigned style = 0;
    std::uint32_t destination = no_destination;
    std::uint32_t enclosing_link = no_destination;
    std::uint32_t image_begin = 0;
};

struct PendingTask {
    std::uint32_t mark_offset = 0;
    bool checked = false;
};

std::string_view strip_quote_spaces(std::string_view line) {
    for (;;) {
        std::size_t i = 0;
        while (i < line.size() && i < 3 && line[i] == ' ') ++i;
        if (i < line.size() && line[i] == '>') {
            ++i;
            if (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
            line.remove_prefix(i);
            continue;
        }
        line.remove_prefix(i);
        return line;
    }
}

std::string_view strip_containers(std::string_view line) {
    for (;;) {
        line = strip_quote_spaces(line);
        if (line.empty()) return line;
        if ((line[0] == '-' || line[0] == '*' || line[0] == '+') &&
            (line.size() == 1 || line[1] == ' ' || line[1] == '\t')) {
            line.remove_prefix(1);
            while (!line.empty() && (line[0] == ' ' || line[0] == '\t')) line.remove_prefix(1);
            continue;
        }
        std::size_t d = 0;
        while (d < line.size() && d < 9 && line[d] >= '0' && line[d] <= '9') ++d;
        if (d > 0 && d < line.size() && (line[d] == '.' || line[d] == ')') &&
            (d + 1 == line.size() || line[d + 1] == ' ' || line[d + 1] == '\t')) {
            line.remove_prefix(d + 1);
            while (!line.empty() && (line[0] == ' ' || line[0] == '\t')) line.remove_prefix(1);
            continue;
        }
        return line;
    }
}

bool is_fence_line(std::string_view line, char fence, bool closing) {
    auto s = closing ? strip_quote_spaces(line) : strip_containers(line);
    if (s.size() < 3 || s[0] != fence) return false;
    std::size_t count = 0;
    while (count < s.size() && s[count] == fence) ++count;
    if (count < 3) return false;
    if (!closing) return true;
    while (count < s.size() && (s[count] == ' ' || s[count] == '\t')) ++count;
    return count == s.size();
}

bool is_setext_underline(std::string_view line) {
    auto s = strip_quote_spaces(line);
    if (s.empty() || (s[0] != '=' && s[0] != '-')) return false;
    const char mark = s[0];
    std::size_t i = 0;
    while (i < s.size() && s[i] == mark) ++i;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    return i == s.size();
}

bool is_rule_line(std::string_view line) {
    auto s = strip_containers(line);
    if (s.empty() || (s[0] != '-' && s[0] != '*' && s[0] != '_')) return false;
    const char mark = s[0];
    unsigned count = 0;
    for (char c : s) {
        if (c == mark) ++count;
        else if (c != ' ' && c != '\t') return false;
    }
    return count >= 3;
}

bool is_blank_line(std::string_view line) {
    auto s = strip_quote_spaces(line);
    for (char c : s) if (c != ' ' && c != '\t') return false;
    return true;
}

class Builder {
public:
    Builder(std::string_view input, const std::function<bool()>& cancelled, const MarkdownLimits* limits)
        : input_(input), cancelled_(cancelled), limits_(limits) {}

    std::optional<MarkdownModel> parse() {
        MD_PARSER parser{};
        parser.flags = MD_FLAG_TABLES | MD_FLAG_TASKLISTS | MD_FLAG_STRIKETHROUGH |
                       MD_FLAG_PERMISSIVEAUTOLINKS | MD_FLAG_COLLAPSEWHITESPACE;
        parser.enter_block = [](MD_BLOCKTYPE type, void* detail, void* self) {
            return static_cast<Builder*>(self)->dispatch(&Builder::enter_block, type, detail);
        };
        parser.leave_block = [](MD_BLOCKTYPE type, void*, void* self) {
            return static_cast<Builder*>(self)->dispatch(&Builder::leave_block, type);
        };
        parser.enter_span = [](MD_SPANTYPE type, void* detail, void* self) {
            return static_cast<Builder*>(self)->dispatch(&Builder::enter_span, type, detail);
        };
        parser.leave_span = [](MD_SPANTYPE type, void*, void* self) {
            return static_cast<Builder*>(self)->dispatch(&Builder::leave_span, type);
        };
        parser.text = [](MD_TEXTTYPE type, const char* bytes, MD_SIZE size, void* self) {
            return static_cast<Builder*>(self)->dispatch(&Builder::text, type, std::string_view(bytes, size));
        };

        if (cancelled_ && cancelled_()) return std::nullopt;
        if (input_.size() > std::numeric_limits<int>::max())
            throw std::length_error("Markdown input exceeds the parser's size limit");
        if (!input_.empty()) {
            const std::size_t n = input_.size();
            // Modest initial reserve avoids early tiny reallocs without inflating peak RSS on aborted parses.
            model_.text.reserve(std::min<std::size_t>(n, 65536));
            model_.blocks.reserve(std::min<std::size_t>(n / 128 + 16, limits_ ? std::min<std::size_t>(limits_->blocks, 1024) : 1024));
            model_.spans.reserve(std::min<std::size_t>(n / 128 + 16, limits_ ? std::min<std::size_t>(limits_->spans, 1024) : 1024));
        }
        const int rc = md_parse(input_.empty() ? "" : input_.data(), offset(input_.size()), &parser, this);
        if (error_) std::rethrow_exception(error_);
        if (rc < 0) throw std::runtime_error("Could not parse Markdown");
        if (rc || stop_requested()) return std::nullopt;
        return std::move(model_);
    }

private:
    bool stop_requested() const {
        return (cancelled_ && cancelled_()) ||
               (limits_ && (model_.blocks.size() > limits_->blocks || model_.spans.size() > limits_->spans ||
                            model_.cells.size() > limits_->cells));
    }

    // Return control to MD4C on error so that it can release its C allocations.
    template<class Method, class... Args>
    int dispatch(Method method, Args... args) noexcept {
        try {
            if ((++callback_count_ & 63) == 0 && stop_requested()) return 1;
            (this->*method)(args...);
            return 0;
        } catch (...) {
            error_ = std::current_exception();
            return 1;
        }
    }

    std::uint32_t line_start(std::uint32_t pos) const noexcept {
        const char* base = input_.data();
        const char* p = base + std::min<std::size_t>(pos, input_.size());
        const char* stop = (pos >= cursor_) ? (base + cursor_) : base;
        while (p > stop && p[-1] != '\n') --p;
        if (p == stop && stop > base && p[-1] != '\n') {
            while (p > base && p[-1] != '\n') --p;
        }
        return static_cast<std::uint32_t>(p - base);
    }

    std::uint32_t line_content_end(std::uint32_t pos) const noexcept {
        const auto n = static_cast<std::uint32_t>(input_.size());
        if (pos >= n) return n;
        const char* base = input_.data();
        const char* p = base + pos;
        const char* limit = base + n;
        // Short inline scan beats libc PLT memchr on typical <128-byte Markdown lines.
        const char* quick = std::min(limit, p + 128);
        while (p < quick && *p != '\n') ++p;
        if (p < limit && *p != '\n') {
            const void* found = std::memchr(p, '\n', static_cast<std::size_t>(limit - p));
            p = found ? static_cast<const char*>(found) : limit;
        }
        auto end = static_cast<std::uint32_t>(p - base);
        if (end > 0 && base[end - 1] == '\r') --end;
        return end;
    }

    std::uint32_t next_line(std::uint32_t content_end) const {
        const auto n = static_cast<std::uint32_t>(input_.size());
        std::uint32_t pos = content_end;
        if (pos < n && input_[pos] == '\r') ++pos;
        if (pos < n && input_[pos] == '\n') ++pos;
        return pos;
    }

    std::string_view line_view(std::uint32_t start, std::uint32_t& end_out) const {
        end_out = line_content_end(start);
        return input_.substr(start, end_out - start);
    }

    void note_source(const char* data, std::size_t size) noexcept {
        if (!data || !size) return;
        const auto rel = reinterpret_cast<std::uintptr_t>(data) - reinterpret_cast<std::uintptr_t>(input_.data());
        if (rel >= input_.size()) return;
        const auto first = static_cast<std::uint32_t>(rel);
        const auto last = static_cast<std::uint32_t>(std::min<std::size_t>(input_.size(), rel + size));
        if (first < block_src_first_) block_src_first_ = first;
        if (last > block_src_last_) block_src_last_ = last;
    }

    void note_inline_attr(const MD_ATTRIBUTE& attr) noexcept {
        if (!attr.text || !attr.size) return;
        const auto rel = reinterpret_cast<std::uintptr_t>(attr.text) - reinterpret_cast<std::uintptr_t>(input_.data());
        if (rel >= input_.size()) return;
        if (rel > 0 && (input_[rel - 1] == '(' || (rel > 1 && input_[rel - 1] == '<' && input_[rel - 2] == '(')))
            note_source(attr.text, attr.size);
    }

    void begin_block(MarkdownKind kind) {
        end_block();
        const auto block_idx = offset(model_.blocks.size());
        auto& block = model_.blocks.emplace_back();
        block.kind = kind;
        block.begin = offset(model_.text.size());
        block.span_begin = offset(model_.spans.size());
        block.cell_begin = offset(model_.cells.size());
        block.source_offset = last_line_;
        block.source_end = last_line_;
        block.list_depth = static_cast<std::uint8_t>(std::min<std::size_t>(lists_.size(), 255));
        block.quote_depth = static_cast<std::uint8_t>(std::min<unsigned>(quote_depth_, 255));
        block.marker_begin = offset(model_.markers.size());
        model_.markers.append(marker_);
        marker_.clear();
        block.marker_end = offset(model_.markers.size());
        block_src_first_ = no_destination;
        block_src_last_ = 0;
        block_fence_char_ = 0;
        if (pending_task_) {
            model_.tasks.push_back({block_idx, pending_task_->mark_offset, pending_task_->checked});
            if (pending_task_->mark_offset < input_.size()) {
                block_src_first_ = pending_task_->mark_offset;
                block_src_last_ = pending_task_->mark_offset + 1;
            }
            pending_task_.reset();
        }
        open_ = true;
    }

    void finalize_source(MarkdownBlock& block) {
        const auto n = static_cast<std::uint32_t>(input_.size());
        std::uint32_t sb = last_line_;
        std::uint32_t se = sb;
        bool advance_cursor = false;

        if (block.kind == MarkdownKind::Rule) {
            std::uint32_t p = cursor_;
            while (p < n) {
                std::uint32_t end = 0;
                const auto lv = line_view(p, end);
                if (is_rule_line(lv)) {
                    sb = p;
                    se = end;
                    advance_cursor = true;
                    break;
                }
                p = next_line(end);
            }
        } else if ((block.kind == MarkdownKind::Code || block.kind == MarkdownKind::Mermaid) &&
                   block_fence_char_ != 0) {
            if (block_src_first_ != no_destination) {
                std::uint32_t ls = line_start(block_src_first_);
                std::uint32_t end = 0;
                if (!is_fence_line(line_view(ls, end), block_fence_char_, false)) {
                    // Opening fence sits immediately before the first content line.
                    std::uint32_t scan = ls;
                    while (scan > cursor_) {
                        std::uint32_t prev = line_start(scan - 1);
                        std::uint32_t pend = 0;
                        if (is_fence_line(line_view(prev, pend), block_fence_char_, false)) {
                            ls = prev;
                            break;
                        }
                        if (!is_blank_line(line_view(prev, pend))) break;
                        scan = prev;
                    }
                }
                sb = ls;
                std::uint32_t last_char = block_src_last_;
                if (last_char > block_src_first_ && input_[last_char - 1] == '\n') --last_char;
                if (last_char > block_src_first_ && input_[last_char - 1] == '\r') --last_char;
                se = line_content_end(last_char);
                std::uint32_t after = next_line(se);
                if (after < n) {
                    std::uint32_t aend = 0;
                    if (is_fence_line(line_view(after, aend), block_fence_char_, true)) se = aend;
                }
                advance_cursor = true;
            } else {
                // Empty fenced block (e.g. ```\n```).
                std::uint32_t p = cursor_;
                while (p < n) {
                    std::uint32_t end = 0;
                    if (is_fence_line(line_view(p, end), block_fence_char_, false)) {
                        sb = p;
                        se = end;
                        std::uint32_t after = next_line(end);
                        while (after < n) {
                            std::uint32_t aend = 0;
                            if (is_fence_line(line_view(after, aend), block_fence_char_, true)) {
                                se = aend;
                                break;
                            }
                            after = next_line(aend);
                        }
                        advance_cursor = true;
                        break;
                    }
                    p = next_line(end);
                }
            }
        } else if (block_src_first_ != no_destination) {
            sb = (block_src_first_ == cursor_ || (block_src_first_ > 0 && input_[block_src_first_ - 1] == '\n'))
                ? block_src_first_ : line_start(block_src_first_);
            std::uint32_t last_char = block_src_last_;
            if (last_char > block_src_first_ && input_[last_char - 1] == '\n') --last_char;
            if (last_char > block_src_first_ && input_[last_char - 1] == '\r') --last_char;
            if (last_char == n || input_[last_char] == '\n') {
                se = (last_char > 0 && input_[last_char - 1] == '\r') ? last_char - 1 : last_char;
            } else if (input_[last_char] == '\r' && last_char + 1 < n && input_[last_char + 1] == '\n') {
                se = last_char;
            } else {
                se = line_content_end(last_char);
            }
            if (block.kind == MarkdownKind::Heading && sb < n && input_[sb] != '#') {
                std::uint32_t first_end = 0;
                const auto head = strip_containers(line_view(sb, first_end));
                if (head.empty() || head[0] != '#') {
                    const std::uint32_t after = next_line(se);
                    if (after < n) {
                        std::uint32_t aend = 0;
                        if (is_setext_underline(line_view(after, aend))) se = aend;
                    }
                }
            }
            advance_cursor = true;
        } else {
            // Empty list item (e.g. "- " or outer item of "- - nested"): locate line without advancing cursor past it.
            std::uint32_t p = cursor_;
            while (p < n) {
                std::uint32_t end = 0;
                if (!is_blank_line(line_view(p, end))) {
                    sb = p;
                    se = end;
                    break;
                }
                p = next_line(end);
            }
        }

        block.source_offset = std::max(last_line_, sb);
        block.source_end = std::max(block.source_offset, se);
        last_line_ = block.source_offset;
        if (advance_cursor) cursor_ = std::max(cursor_, next_line(block.source_end));
    }

    void end_block() {
        if (!open_) return;
        auto& block = model_.blocks.back();
        // Verbatim callbacks terminate even the final line. Block separation is
        // supplied by the renderer, so drop that one terminal newline.
        if ((block.kind == MarkdownKind::Code || block.kind == MarkdownKind::Html ||
             block.kind == MarkdownKind::Mermaid) &&
            model_.text.size() > block.begin && model_.text.back() == '\n') model_.text.pop_back();
        block.end = offset(model_.text.size());
        block.span_end = offset(model_.spans.size());
        block.cell_end = offset(model_.cells.size());
        finalize_source(block);
        open_ = false;
    }

    void finish_item() {
        if (!marker_.empty()) begin_block(MarkdownKind::Paragraph);
        end_block();
    }

    void enter_block(MD_BLOCKTYPE type, void* detail) {
        switch (type) {
        case MD_BLOCK_QUOTE: end_block(); ++quote_depth_; break;
        case MD_BLOCK_UL: finish_item(); lists_.push_back({}); break;
        case MD_BLOCK_OL: {
            finish_item();
            const auto& list = *static_cast<MD_BLOCK_OL_DETAIL*>(detail);
            lists_.push_back({list.mark_delimiter, list.start});
            break;
        }
        case MD_BLOCK_LI: {
            const auto& item = *static_cast<MD_BLOCK_LI_DETAIL*>(detail);
            auto& list = lists_.back();
            if (item.is_task) {
                marker_ = item.task_mark == ' ' ? "☐" : "☑";
                pending_task_ = PendingTask{item.task_mark_offset, item.task_mark != ' '};
            } else {
                pending_task_.reset();
                if (list.delimiter) {
                    char buf[16];
                    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf) - 1, list.next);
                    *ptr++ = list.delimiter;
                    marker_.assign(buf, static_cast<std::size_t>(ptr - buf));
                } else marker_ = "•";
            }
            ++list.next;
            break;
        }
        case MD_BLOCK_P: begin_block(MarkdownKind::Paragraph); break;
        case MD_BLOCK_H:
            begin_block(MarkdownKind::Heading);
            model_.blocks.back().level = static_cast<std::uint8_t>(static_cast<MD_BLOCK_H_DETAIL*>(detail)->level);
            break;
        case MD_BLOCK_CODE: {
            const auto& code = *static_cast<MD_BLOCK_CODE_DETAIL*>(detail);
            const bool mermaid = code.fence_char && code.lang.size == 7 &&
                                 g_ascii_strncasecmp(code.lang.text, "mermaid", 7) == 0;
            begin_block(mermaid ? MarkdownKind::Mermaid : MarkdownKind::Code);
            block_fence_char_ = code.fence_char;
            if (code.info.size) note_source(code.info.text, code.info.size);
            else if (code.lang.size) note_source(code.lang.text, code.lang.size);
            break;
        }
        case MD_BLOCK_HR: begin_block(MarkdownKind::Rule); break;
        case MD_BLOCK_HTML: begin_block(MarkdownKind::Html); break;
        case MD_BLOCK_THEAD: table_header_ = true; break;
        case MD_BLOCK_TR: begin_block(table_header_ ? MarkdownKind::TableHeader : MarkdownKind::TableRow); break;
        case MD_BLOCK_TD:
        case MD_BLOCK_TH: {
            if (model_.blocks.back().cell_begin != model_.cells.size()) model_.text.push_back('\t');
            const auto align = static_cast<MD_BLOCK_TD_DETAIL*>(detail)->align;
            const auto pos = offset(model_.text.size());
            static constexpr MarkdownAlign aligns[] = {MarkdownAlign::Default, MarkdownAlign::Left,
                                                       MarkdownAlign::Center, MarkdownAlign::Right};
            model_.cells.push_back({pos, pos, aligns[align]});
            break;
        }
        default: break;
        }
    }

    void leave_block(MD_BLOCKTYPE type) {
        switch (type) {
        case MD_BLOCK_QUOTE: end_block(); --quote_depth_; break;
        case MD_BLOCK_LI: finish_item(); break;
        case MD_BLOCK_UL: case MD_BLOCK_OL: lists_.pop_back(); break;
        case MD_BLOCK_THEAD: table_header_ = false; break;
        case MD_BLOCK_TH: case MD_BLOCK_TD: model_.cells.back().end = offset(model_.text.size()); break;
        case MD_BLOCK_DOC: case MD_BLOCK_P: case MD_BLOCK_H: case MD_BLOCK_HR:
        case MD_BLOCK_CODE: case MD_BLOCK_HTML: case MD_BLOCK_TR: end_block(); break;
        default: break;
        }
    }

    std::uint32_t destination(const MD_ATTRIBUTE& attr) {
        const auto index = offset(model_.destinations.size());
        model_.destinations.push_back(attribute(attr));
        return index;
    }

    void enter_span(MD_SPANTYPE type, void* detail) {
        // MD4C omits paragraph callbacks for tight list items.
        if (!open_) begin_block(MarkdownKind::Paragraph);
        styles_.push_back(style_);
        if (style_.style & MdImage) return; // The outer image uses all nested text as its alt.
        switch (type) {
        case MD_SPAN_EM: style_.style |= MdEmphasis; break;
        case MD_SPAN_STRONG: style_.style |= MdStrong; break;
        case MD_SPAN_DEL: style_.style |= MdStrike; break;
        case MD_SPAN_CODE: style_.style |= MdCode; break;
        case MD_SPAN_A: {
            const auto& href = static_cast<MD_SPAN_A_DETAIL*>(detail)->href;
            note_inline_attr(href);
            style_.style |= MdLink;
            style_.destination = destination(href);
            break;
        }
        case MD_SPAN_IMG: {
            const auto& src = static_cast<MD_SPAN_IMG_DETAIL*>(detail)->src;
            note_inline_attr(src);
            style_.style |= MdImage;
            style_.enclosing_link = style_.destination;
            style_.destination = destination(src);
            style_.image_begin = offset(model_.text.size());
            break;
        }
        default: break;
        }
    }

    void leave_span(MD_SPANTYPE type) {
        if (type == MD_SPAN_IMG && !(styles_.back().style & MdImage) && style_.image_begin == model_.text.size()) {
            model_.text.append("￼"); // U+FFFC object replacement character for empty alt text.
            style_run(style_.image_begin);
        }
        style_ = styles_.back();
        styles_.pop_back();
    }

    void style_run(std::uint32_t begin) {
        if (!style_.style || model_.text.size() == begin) return;
        const auto end = offset(model_.text.size());
        if (model_.spans.size() > model_.blocks.back().span_begin) {
            auto& prev = model_.spans.back();
            if (prev.end == begin && prev.style == style_.style && prev.destination == style_.destination &&
                prev.enclosing_link == style_.enclosing_link) {
                prev.end = end;
                return;
            }
        }
        model_.spans.push_back({begin, end, style_.style, style_.destination, style_.enclosing_link});
    }

    void text(MD_TEXTTYPE type, std::string_view value) {
        if (!open_) begin_block(MarkdownKind::Paragraph);
        note_source(value.data(), value.size());
        const auto begin = offset(model_.text.size());
        append_text(model_.text, type, value);
        style_run(begin);
    }

    std::string_view input_;
    const std::function<bool()>& cancelled_;
    const MarkdownLimits* limits_;
    MarkdownModel model_;
    std::exception_ptr error_;
    std::vector<List> lists_;
    std::vector<Inline> styles_;
    Inline style_;
    std::string marker_;
    std::optional<PendingTask> pending_task_;
    unsigned quote_depth_ = 0, callback_count_ = 0;
    std::uint32_t last_line_ = 0, cursor_ = 0;
    std::uint32_t block_src_first_ = no_destination, block_src_last_ = 0;
    char block_fence_char_ = 0;
    bool open_ = false, table_header_ = false;
};

} // namespace

std::optional<MarkdownModel> parse_markdown(std::string_view input, const std::function<bool()>& cancelled,
                                           const MarkdownLimits* limits) {
    return Builder(input, cancelled, limits).parse();
}

} // namespace slate
