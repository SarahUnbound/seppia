#include "text/chat_frame.h"

#include "text/unicode.h"

#include <utf8proc/utf8proc.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace seppia::text::detail {
namespace {

namespace uni = unicode;

bool is_header_ident_byte(char ch) noexcept {
    const unsigned char u = static_cast<unsigned char>(ch);
    return (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') ||
           u == '_' || u == '.' || u == ':' || u == '/' || u == '-';
}

bool is_unicode_word_codepoint(std::int32_t cp) noexcept {
    if (cp == '_') return true;
    const utf8proc_category_t cat = utf8proc_category(static_cast<utf8proc_int32_t>(cp));
    return cat == UTF8PROC_CATEGORY_LU || cat == UTF8PROC_CATEGORY_LL ||
           cat == UTF8PROC_CATEGORY_LT || cat == UTF8PROC_CATEGORY_LM ||
           cat == UTF8PROC_CATEGORY_LO || cat == UTF8PROC_CATEGORY_ND ||
           cat == UTF8PROC_CATEGORY_NL || cat == UTF8PROC_CATEGORY_NO;
}

std::int32_t decode_utf8_at(std::string_view input, std::size_t pos, std::size_t& out_len) noexcept {
    if (pos >= input.size()) {
        out_len = 0;
        return 0;
    }
    utf8proc_int32_t cp = -1;
    const utf8proc_ssize_t n = utf8proc_iterate(
        reinterpret_cast<const utf8proc_uint8_t*>(input.data() + pos),
        static_cast<utf8proc_ssize_t>(input.size() - pos), &cp);
    if (n <= 0 || cp < 0) {
        out_len = 1;
        return 0xFFFD;
    }
    out_len = static_cast<std::size_t>(n);
    return static_cast<std::int32_t>(cp);
}

bool is_ascii_whitespace(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

AlternateTagCandidate probe_alternate_tag(std::string_view text, std::string_view wrapper,
                                          const TagToolSpec& spec) {
    if (wrapper.empty()) return {};
    const std::size_t offset = text.find(wrapper);
    if (offset == std::string_view::npos) {
        return {partial_tag_suffix(text, wrapper) > 0 ? AlternateTagState::partial
                                                      : AlternateTagState::absent};
    }
    const std::size_t end = offset + wrapper.size();
    const std::string_view after = lstrip_unicode(text.substr(end));
    if (after.empty() || spec.invoke_open.starts_with(after)) {
        return {AlternateTagState::partial, offset};
    }
    if (!after.starts_with(spec.invoke_open)) {
        return {AlternateTagState::literal, offset};
    }
    const std::string_view name = after.substr(spec.invoke_open.size());
    const std::size_t close = name.find(spec.invoke_name_close);
    if (name.find('<') < close ||
        (close != std::string_view::npos && lstrip_unicode(name.substr(0, close)).empty())) {
        return {AlternateTagState::literal, offset};
    }
    return {close == std::string_view::npos ? AlternateTagState::partial
                                            : AlternateTagState::invocation, offset};
}

}  // namespace

void HeaderFramer::on_tool_closed() {
    if (state_ == State::body && body_kind_ == BodyKind::tool) {
        body_kind_ = BodyKind::content;
    }
}

void HeaderFramer::close_body(const FrameSink& sink) {
    if (state_ != State::body) {
        if (state_ == State::header) {
            state_ = State::outside;
            header_ids_.clear();
        }
        return;
    }
    const std::string tail = sink.detok_flush();
    if (!tail.empty()) {
        feed(tail, sink);
        sink.drain_pending_text();
    }
    if (sink.is_stopped()) return;
    if (body_kind_ == BodyKind::tool) sink.on_tool_end();
    sink.on_body_end();
    state_ = State::outside;
    body_kind_ = BodyKind::none;
}

void HeaderFramer::feed_token(int32_t token, const FrameSink& sink) {
    const FormatData& fmt = *fmt_;
    if (const auto it = fmt.content_kind.find(token); it != fmt.content_kind.end()) {
        if (state_ == State::body) {
            close_body(sink);
            if (sink.is_stopped()) return;
        } else if (state_ == State::header) {
            header_ = fmt.tokenizer.decode_lossy(header_ids_);
        } else {
            header_.clear();
        }
        header_ids_.clear();
        state_ = State::body;
        switch (it->second) {
            case ContentTokenKind::thinking:
                body_kind_ = BodyKind::thinking;
                break;
            case ContentTokenKind::content:
                body_kind_ = BodyKind::content;
                break;
            case ContentTokenKind::tool_json:
                body_kind_ = BodyKind::tool;
                sink.on_tool_begin(ToolFraming::structured_channel, uni::py_strip(header_));
                break;
            case ContentTokenKind::tool_tag:
                body_kind_ = BodyKind::tool;
                sink.on_tool_begin(ToolFraming::inline_xml, uni::py_strip(header_));
                break;
            case ContentTokenKind::tool_token:
                body_kind_ = BodyKind::tool;
                sink.on_tool_begin(ToolFraming::control_token_json, uni::py_strip(header_));
                break;
        }
        return;
    }
    if (fmt.tokenizer.is_special(token)) {
        if (fmt.turn_open_id >= 0 && token == fmt.turn_open_id) {
            close_body(sink);
            state_ = State::header;
            header_ids_.clear();
        } else if (fmt.turn_close_id >= 0 && token == fmt.turn_close_id) {
            close_body(sink);
            state_ = State::outside;
        }
        return;
    }
    if (state_ == State::header) {
        if (header_ids_.size() < k_max_header_tokens) header_ids_.push_back(token);
    } else if (state_ == State::body) {
        if (body_kind_ == BodyKind::thinking || sink.is_in_think_tag()) {
            sink.adjust_reasoning_tokens(1);
        }
        const std::string decoded = sink.detok_push(token);
        if (!decoded.empty()) feed(decoded, sink);
    }
}

void HeaderFramer::feed(std::string_view chunk, const FrameSink& sink) {
    if (chunk.empty() || state_ != State::body) return;
    if (body_kind_ == BodyKind::thinking) {
        sink.on_reasoning(chunk);
    } else if (body_kind_ == BodyKind::content) {
        sink.on_content(chunk);
    } else if (body_kind_ == BodyKind::tool) {
        sink.on_tool_chunk(chunk);
    }
}

void HeaderFramer::flush(const FrameSink& sink) { close_body(sink); }

void TagFramer::on_tool_closed() {
    body_kind_ = BodyKind::content;
    think_tool_buf_.clear();
}

void TagFramer::release_probe(const FrameSink& sink) {
    if (!probe_.has_value()) return;
    const std::string held = std::move(probe_->held);
    const std::size_t open_tag_bytes = probe_->open_tag_bytes;
    const int probed_tokens = probe_->probed_tokens;
    probe_.reset();
    if (body_kind_ != BodyKind::thinking || open_tag_bytes > held.size()) {
        if (!held.empty()) feed(held, sink);
        return;
    }
    route_thinking(std::string_view(held).substr(0, open_tag_bytes), sink, 1);
    if (open_tag_bytes < held.size()) {
        route_thinking(std::string_view(held).substr(open_tag_bytes), sink,
                       std::max(0, probed_tokens - 1));
    }
}

bool TagFramer::probe_token(int32_t token, const FrameSink& sink) {
    const FormatData& fmt = *fmt_;
    const TagToolSpec& tag_spec = fmt.dialect.tag_tools;
    if (!probe_.has_value()) return false;
    if (!tag_spec.active() || fmt.tokenizer.is_special(token) || fmt.stop_ids.contains(token) ||
        fmt.content_kind.contains(token)) {
        release_probe(sink);
        return false;
    }
    sink.adjust_reasoning_tokens(1);
    ++probe_->probed_tokens;
    probe_->held += sink.detok_push(token);
    const std::string_view after =
        lstrip_unicode(std::string_view(probe_->held).substr(probe_->open_tag_bytes));
    if (after.size() < tag_spec.invoke_open.size()) {
        if (!tag_spec.invoke_open.starts_with(after) ||
            probe_->probed_tokens > k_max_think_tool_probe_tokens) {
            release_probe(sink);
        }
        return true;
    }
    if (!after.starts_with(tag_spec.invoke_open)) {
        release_probe(sink);
        return true;
    }
    const std::string body = probe_->held.substr(probe_->open_tag_bytes);
    const int rollback_tokens = probe_->probed_tokens;
    probe_.reset();
    sink.adjust_reasoning_tokens(-rollback_tokens);
    close_body(sink);
    if (sink.is_stopped()) return true;
    body_kind_ = BodyKind::tool;
    sink.on_tool_begin(ToolFraming::inline_xml);
    sink.on_tool_chunk(body);
    return true;
}

void TagFramer::flush_tool_tag_buf(const FrameSink& sink) {
    if (think_tool_buf_.text.empty()) return;
    const std::string held = std::move(think_tool_buf_.text);
    think_tool_buf_.clear();
    if (body_kind_ == BodyKind::thinking) sink.on_reasoning(held);
    else sink.on_content(held);
}

void TagFramer::emit_thinking_prefix(std::size_t bytes, const FrameSink& sink) {
    if (bytes == 0) return;
    const std::string head = think_tool_buf_.text.substr(0, bytes);
    think_tool_buf_.text.erase(0, bytes);
    think_tool_buf_.trim_prefix(bytes);
    sink.on_reasoning(head);
}

bool TagFramer::handle_thinking_candidate(const AlternateTagCandidate& candidate,
                                          const FrameSink& sink, std::string_view wrapper) {
    if (candidate.state == AlternateTagState::partial) {
        if (think_tool_buf_.text.size() > k_max_alternate_think_tool_probe_bytes) {
            flush_tool_tag_buf(sink);
        }
        return true;
    }
    if (candidate.state != AlternateTagState::literal) return false;

    const std::size_t next_wrapper = think_tool_buf_.text.find(wrapper, wrapper.size());
    if (next_wrapper != std::string::npos) {
        emit_thinking_prefix(next_wrapper, sink);
        route_thinking({}, sink);
        return true;
    }
    const std::size_t safe = think_tool_buf_.text.size() -
                             partial_tag_suffix(think_tool_buf_.text, wrapper);
    if (safe < think_tool_buf_.text.size()) {
        emit_thinking_prefix(safe, sink);
        return true;
    }
    flush_tool_tag_buf(sink);
    return true;
}

void TagFramer::begin_thinking_tool(const FrameSink& sink) {
    const std::string body = std::move(think_tool_buf_.text);
    const int probe_tokens = think_tool_buf_.token_count();
    think_tool_buf_.clear();
    if (probe_tokens != 0) sink.adjust_reasoning_tokens(-probe_tokens);
    sink.on_body_end();
    if (sink.is_stopped()) return;
    body_kind_ = BodyKind::tool;
    sink.on_tool_begin(ToolFraming::inline_xml, {}, true);
    sink.on_tool_chunk(body);
}

void TagFramer::route_thinking(std::string_view chunk, const FrameSink& sink, int token_count) {
    const FormatData& fmt = *fmt_;
    const TagToolSpec& spec = fmt.dialect.alternate_tag_tools;
    const std::string_view wrapper = fmt.dialect.alternate_tool_open;
    if (!sink.has_tools() || !spec.active() || wrapper.empty()) {
        sink.on_reasoning(chunk);
        return;
    }

    think_tool_buf_.append(chunk, token_count);
    const AlternateTagCandidate candidate =
        probe_alternate_tag(think_tool_buf_.text, wrapper, spec);
    if (candidate.state == AlternateTagState::absent ||
        (candidate.state == AlternateTagState::partial &&
         candidate.offset == std::string_view::npos)) {
        const std::size_t safe =
            think_tool_buf_.text.size() -
            partial_tag_suffix(think_tool_buf_.text, wrapper);
        emit_thinking_prefix(safe, sink);
        if (think_tool_buf_.text.size() > k_max_alternate_think_tool_probe_bytes) {
            flush_tool_tag_buf(sink);
        }
        return;
    }
    emit_thinking_prefix(candidate.offset, sink);
    if (handle_thinking_candidate(candidate, sink, wrapper)) return;
    begin_thinking_tool(sink);
}

void TagFramer::close_body(const FrameSink& sink) {
    const std::string tail = sink.detok_flush();
    if (!tail.empty()) {
        if (body_kind_ == BodyKind::thinking) {
            route_thinking(tail, sink, pending_think_decoder_tokens_);
        } else {
            feed(tail, sink);
        }
        sink.drain_pending_text();
    }
    pending_think_decoder_tokens_ = 0;
    if (sink.is_stopped()) return;
    if (body_kind_ != BodyKind::tool) {
        flush_tool_tag_buf(sink);
        if (sink.is_stopped()) return;
    } else {
        sink.on_tool_end();
    }
    sink.on_body_end();
    body_kind_ = BodyKind::content;
}

void TagFramer::route_content(std::string_view chunk, const FrameSink& sink, int token_count) {
    const FormatData& fmt = *fmt_;
    const ToolFraming tool_framing = fmt.effective_tool_framing();
    const std::string_view tool_open = fmt.tool_open_tag();
    const std::string_view alternate_open =
        sink.has_tools() && fmt.dialect.alternate_tag_tools.active()
            ? fmt.dialect.alternate_tool_open
            : std::string_view{};
    if (tool_framing == ToolFraming::control_token_json ||
        (tool_open.empty() && alternate_open.empty())) {
        sink.on_content(chunk);
        return;
    }
    think_tool_buf_.append(chunk, token_count);
    auto& text = think_tool_buf_.text;
    const std::size_t primary_hit =
        tool_open.empty() ? std::string::npos : text.find(tool_open);
    const AlternateTagCandidate alternate_candidate =
        probe_alternate_tag(text, alternate_open, fmt.dialect.alternate_tag_tools);
    const std::size_t alternate_hit = alternate_candidate.offset;
    const std::size_t hit = std::min(primary_hit, alternate_hit);
    if (hit == std::string::npos) {
        const std::size_t alternate_suffix = alternate_candidate.state == AlternateTagState::partial
                                                 ? partial_tag_suffix(text, alternate_open)
                                                 : 0;
        const std::size_t safe =
            text.size() - std::max(partial_tag_suffix(text, tool_open), alternate_suffix);
        if (safe == 0) return;
        const std::string head = text.substr(0, safe);
        text.erase(0, safe);
        think_tool_buf_.trim_prefix(safe);
        sink.on_content(head);
        return;
    }
    route_content_candidate(sink, tool_open, alternate_open, primary_hit, alternate_candidate,
                            tool_framing);
}

void TagFramer::route_content_candidate(const FrameSink& sink, std::string_view tool_open,
                                        std::string_view alternate_open, std::size_t primary_hit,
                                        const AlternateTagCandidate& alternate_candidate,
                                        ToolFraming tool_framing) {
    const std::size_t alternate_hit = alternate_candidate.offset;
    const bool alternate_tags = alternate_hit < primary_hit;
    const std::size_t hit = std::min(primary_hit, alternate_hit);
    const std::string_view matched_open = alternate_tags ? alternate_open : tool_open;
    auto& text = think_tool_buf_.text;
    if (alternate_tags) {
        if (alternate_candidate.state == AlternateTagState::partial) {
            if (hit != 0) {
                const std::string head = text.substr(0, hit);
                text.erase(0, hit);
                think_tool_buf_.trim_prefix(hit);
                sink.on_content(head);
            }
            if (text.size() <= k_max_alternate_think_tool_probe_bytes || sink.is_stopped()) return;
            flush_tool_tag_buf(sink);
            return;
        }
        if (alternate_candidate.state == AlternateTagState::literal) {
            const std::size_t literal_end = hit + matched_open.size();
            const std::string literal = text.substr(0, literal_end);
            text.erase(0, literal_end);
            think_tool_buf_.trim_prefix(literal_end);
            sink.on_content(literal);
            if (!text.empty() && !sink.is_stopped()) route_content({}, sink);
            return;
        }
    }
    const std::string head = text.substr(0, hit);
    const std::string rest = text.substr(hit + matched_open.size());
    think_tool_buf_.trim_prefix(hit);
    const int tool_tokens = think_tool_buf_.token_count();
    think_tool_buf_.clear();
    if (tool_tokens != 0) sink.adjust_reasoning_tokens(-tool_tokens);
    if (!head.empty()) sink.on_content(head);
    if (sink.is_stopped()) return;
    sink.on_body_end();
    if (sink.is_stopped()) return;
    body_kind_ = BodyKind::tool;
    sink.on_tool_begin(tool_framing, {}, alternate_tags);
    if (!rest.empty()) sink.on_tool_chunk(rest);
}

void TagFramer::feed_token(int32_t token, const FrameSink& sink) {
    const FormatData& fmt = *fmt_;
    if (const auto it = fmt.content_kind.find(token); it != fmt.content_kind.end()) {
        const bool is_inline_xml = fmt.effective_tool_framing() == ToolFraming::inline_xml;
        const bool stay_literal =
            (body_kind_ == BodyKind::thinking && token != fmt.think_close_id) ||
            (body_kind_ == BodyKind::tool && is_inline_xml && token != fmt.tool_close_id &&
             token != fmt.tool_open_id);
        if (stay_literal) {
            if (body_kind_ == BodyKind::thinking) sink.adjust_reasoning_tokens(1);
            std::string decoded = sink.detok_push(token);
            if (body_kind_ == BodyKind::thinking && token == fmt.tool_open_id && sink.has_tools() &&
                is_inline_xml) {
                const std::size_t tag_bytes = decoded.size();
                probe_.emplace(ThinkToolProbe{std::move(decoded), tag_bytes, 1});
                return;
            }
            if (!decoded.empty()) {
                if (body_kind_ == BodyKind::thinking) {
                    route_thinking(decoded, sink, pending_think_decoder_tokens_ + 1);
                    pending_think_decoder_tokens_ = 0;
                } else {
                    feed(decoded, sink);
                }
            } else if (body_kind_ == BodyKind::thinking) {
                ++pending_think_decoder_tokens_;
            }
            return;
        }
        if (body_kind_ == BodyKind::content && token == fmt.tool_close_id) return;
        close_body(sink);
        if (sink.is_stopped()) return;
        switch (it->second) {
            case ContentTokenKind::thinking:
                body_kind_ = BodyKind::thinking;
                break;
            case ContentTokenKind::content:
                body_kind_ = BodyKind::content;
                break;
            case ContentTokenKind::tool_json:
                body_kind_ = BodyKind::tool;
                sink.on_tool_begin(ToolFraming::structured_channel);
                break;
            case ContentTokenKind::tool_tag:
                body_kind_ = BodyKind::tool;
                sink.on_tool_begin(ToolFraming::inline_xml);
                break;
            case ContentTokenKind::tool_token:
                body_kind_ = BodyKind::tool;
                sink.on_tool_begin(ToolFraming::control_token_json);
                break;
        }
        if (fmt.think_close_id >= 0 && token == fmt.think_close_id) {
            sink.on_post_think_close();
        }
        return;
    }
    if (fmt.tokenizer.is_special(token)) {
        if (fmt.turn_close_id >= 0 && token == fmt.turn_close_id) close_body(sink);
        return;
    }
    const bool reasoning = body_kind_ == BodyKind::thinking || sink.is_in_think_tag();
    if (reasoning) sink.adjust_reasoning_tokens(1);
    const std::string decoded = sink.detok_push(token);
    if (!decoded.empty()) {
        if (body_kind_ == BodyKind::thinking) {
            route_thinking(decoded, sink, pending_think_decoder_tokens_ + 1);
            pending_think_decoder_tokens_ = 0;
        } else if (body_kind_ == BodyKind::content && reasoning) {
            route_content(decoded, sink, pending_think_decoder_tokens_ + 1);
            pending_think_decoder_tokens_ = 0;
        } else {
            feed(decoded, sink);
        }
    } else if (reasoning) {
        ++pending_think_decoder_tokens_;
    }
}

void TagFramer::feed(std::string_view chunk, const FrameSink& sink) {
    if (chunk.empty()) return;
    if (body_kind_ == BodyKind::thinking) {
        route_thinking(chunk, sink, pending_think_decoder_tokens_);
        pending_think_decoder_tokens_ = 0;
    } else if (body_kind_ == BodyKind::content) {
        route_content(chunk, sink);
    } else if (body_kind_ == BodyKind::tool) {
        sink.on_tool_chunk(chunk);
    }
}

void TagFramer::flush(const FrameSink& sink) {
    if (probe_.has_value()) release_probe(sink);
    close_body(sink);
}

RecipientFramer::RecipientFramer(const FormatData& fmt) noexcept
    : fmt_(&fmt),
      prefix_full_(fmt.dialect.recipient_prefix),
      prefix_bare_(lstrip_ascii_spaces(fmt.dialect.recipient_prefix)),
      message_sep_(fmt.dialect.message_sep),
      modifier_prefix_(fmt.dialect.header_modifier_prefix),
      allow_bare_switch_(fmt.dialect.allow_bare_recipient_switch) {}

void RecipientFramer::clear_candidate() noexcept {
    header_phase_ = HeaderPhase::idle;
    is_matching_full_prefix_ = false;
    match_offset_bytes_ = 0;
    recipient_offset_bytes_ = 0;
    recipient_bytes_ = 0;
    modifier_bytes_ = 0;
    candidate_buf_.clear();
}

void RecipientFramer::on_tool_closed() {
    state_ = State::after_tool;
    is_after_word_char_ = false;
    clear_candidate();
    inter_turn_whitespace_.clear();
}

void RecipientFramer::update_word_boundary(std::string_view emitted) noexcept {
    std::size_t pos = 0;
    while (pos < emitted.size()) {
        std::size_t len = 0;
        const std::int32_t cp = decode_utf8_at(emitted, pos, len);
        is_after_word_char_ = is_unicode_word_codepoint(cp);
        pos += len;
    }
}

void RecipientFramer::emit_literal(std::string_view chunk, const FrameSink& sink) {
    if (chunk.empty()) return;
    update_word_boundary(chunk);
    if (state_ == State::body_reasoning) {
        sink.on_reasoning(chunk);
    } else {
        sink.on_content(chunk);
    }
}

void RecipientFramer::flush_inter_turn_whitespace(const FrameSink& sink) {
    if (inter_turn_whitespace_.empty()) return;
    const std::string ws = std::move(inter_turn_whitespace_);
    inter_turn_whitespace_.clear();
    emit_literal(ws, sink);
}

void RecipientFramer::commit_header(const FrameSink& sink) {
    const std::string recipient = candidate_buf_.substr(recipient_offset_bytes_, recipient_bytes_);
    clear_candidate();
    inter_turn_whitespace_.clear();
    if (state_ == State::body_reasoning || state_ == State::body_content) {
        sink.on_body_end();
        if (sink.is_stopped()) return;
    }
    is_after_word_char_ = false;
    const ChatDialect& d = fmt_->dialect;
    if (!d.text_channel.empty() && recipient == d.text_channel) {
        state_ = State::body_content;
    } else if ((!d.thinking_channel.empty() && recipient == d.thinking_channel) ||
               (!d.thinking_channel_alt.empty() && recipient == d.thinking_channel_alt)) {
        state_ = State::body_reasoning;
    } else {
        state_ = State::body_tool;
        sink.on_tool_begin(fmt_->effective_tool_framing(), recipient);
    }
}

bool RecipientFramer::try_start_candidate(std::string_view piece, const FrameSink& sink) {
    if (state_ == State::after_tool && piece.size() == 1 && is_ascii_whitespace(piece[0])) {
        if (inter_turn_whitespace_.size() < k_max_recipient_header_bytes) {
            inter_turn_whitespace_.push_back(piece[0]);
            is_after_word_char_ = false;
            return true;
        }
        flush_inter_turn_whitespace(sink);
        state_ = State::body_content;
        if (sink.is_stopped()) return true;
    }
    const bool can_full = !prefix_full_.empty() && prefix_full_.starts_with(piece);
    const bool can_bare =
        !prefix_bare_.empty() && prefix_bare_.starts_with(piece) &&
        (state_ == State::turn_start || state_ == State::after_tool ||
         (allow_bare_switch_ && !is_after_word_char_));
    if (can_full || can_bare) {
        header_phase_ = HeaderPhase::prefix;
        is_matching_full_prefix_ = can_full;
        candidate_buf_.assign(piece);
        match_offset_bytes_ = piece.size();
        const std::string_view target = can_full ? prefix_full_ : prefix_bare_;
        if (match_offset_bytes_ == target.size()) {
            header_phase_ = HeaderPhase::recipient;
            recipient_offset_bytes_ = candidate_buf_.size();
            recipient_bytes_ = 0;
        }
        return true;
    }
    return false;
}

RecipientFramer::CandidateStep RecipientFramer::advance_candidate(std::string_view piece) {
    if (candidate_buf_.size() + piece.size() > k_max_recipient_header_bytes) {
        return CandidateStep::rejected;
    }
    if (header_phase_ == HeaderPhase::prefix) {
        const std::string_view target = is_matching_full_prefix_ ? prefix_full_ : prefix_bare_;
        if (match_offset_bytes_ + piece.size() > target.size() ||
            target.compare(match_offset_bytes_, piece.size(), piece) != 0) {
            return CandidateStep::rejected;
        }
        candidate_buf_.append(piece);
        match_offset_bytes_ += piece.size();
        if (match_offset_bytes_ == target.size()) {
            header_phase_ = HeaderPhase::recipient;
            recipient_offset_bytes_ = candidate_buf_.size();
            recipient_bytes_ = 0;
        }
        return CandidateStep::accepted;
    }
    if (header_phase_ == HeaderPhase::recipient) {
        if (piece.size() == 1 && is_header_ident_byte(piece[0])) {
            candidate_buf_.append(piece);
            ++recipient_bytes_;
            return CandidateStep::accepted;
        }
        if (recipient_bytes_ > 0 && !modifier_prefix_.empty() &&
            modifier_prefix_.starts_with(piece)) {
            candidate_buf_.append(piece);
            match_offset_bytes_ = piece.size();
            header_phase_ = match_offset_bytes_ == modifier_prefix_.size()
                                ? HeaderPhase::modifier_value
                                : HeaderPhase::modifier_key;
            modifier_bytes_ = 0;
            return CandidateStep::accepted;
        }
        if (recipient_bytes_ > 0 && !message_sep_.empty() && message_sep_.starts_with(piece)) {
            candidate_buf_.append(piece);
            match_offset_bytes_ = piece.size();
            if (match_offset_bytes_ == message_sep_.size()) return CandidateStep::committed;
            header_phase_ = HeaderPhase::message_sep;
            return CandidateStep::accepted;
        }
        return CandidateStep::rejected;
    }
    if (header_phase_ == HeaderPhase::modifier_key) {
        if (match_offset_bytes_ + piece.size() > modifier_prefix_.size() ||
            modifier_prefix_.compare(match_offset_bytes_, piece.size(), piece) != 0) {
            return CandidateStep::rejected;
        }
        candidate_buf_.append(piece);
        match_offset_bytes_ += piece.size();
        if (match_offset_bytes_ == modifier_prefix_.size()) {
            header_phase_ = HeaderPhase::modifier_value;
            modifier_bytes_ = 0;
        }
        return CandidateStep::accepted;
    }
    if (header_phase_ == HeaderPhase::modifier_value) {
        if (piece.size() == 1 && is_header_ident_byte(piece[0])) {
            candidate_buf_.append(piece);
            ++modifier_bytes_;
            return CandidateStep::accepted;
        }
        if (modifier_bytes_ > 0 && !message_sep_.empty() && message_sep_.starts_with(piece)) {
            candidate_buf_.append(piece);
            match_offset_bytes_ = piece.size();
            if (match_offset_bytes_ == message_sep_.size()) return CandidateStep::committed;
            header_phase_ = HeaderPhase::message_sep;
            return CandidateStep::accepted;
        }
        return CandidateStep::rejected;
    }
    if (match_offset_bytes_ + piece.size() > message_sep_.size() ||
        message_sep_.compare(match_offset_bytes_, piece.size(), piece) != 0) {
        return CandidateStep::rejected;
    }
    candidate_buf_.append(piece);
    match_offset_bytes_ += piece.size();
    return match_offset_bytes_ == message_sep_.size() ? CandidateStep::committed
                                                      : CandidateStep::accepted;
}

void RecipientFramer::emit_candidate_head_and_queue_replay(std::string& replay_buf,
                                                           std::size_t& replay_pos,
                                                           std::string_view failed_piece,
                                                           const FrameSink& sink) {
    const std::string failed = std::move(candidate_buf_);
    clear_candidate();
    if (state_ == State::after_tool) {
        flush_inter_turn_whitespace(sink);
        state_ = State::body_content;
    } else if (state_ == State::turn_start) {
        state_ = State::body_content;
    }
    if (sink.is_stopped() || failed.empty()) return;
    std::size_t first_len = 0;
    (void)decode_utf8_at(failed, 0, first_len);
    emit_literal(std::string_view(failed).substr(0, first_len), sink);
    if (sink.is_stopped()) return;

    std::string next_replay;
    const std::size_t existing_rem = replay_buf.size() - replay_pos;
    next_replay.reserve((failed.size() - first_len) + failed_piece.size() + existing_rem);
    next_replay.append(failed, first_len, std::string::npos);
    next_replay.append(failed_piece);
    next_replay.append(replay_buf, replay_pos, existing_rem);
    replay_buf = std::move(next_replay);
    replay_pos = 0;
}

void RecipientFramer::scan_bytes(std::string_view input, const FrameSink& sink) {
    std::string replay_buf;
    std::size_t replay_pos = 0;
    std::size_t input_pos = 0;

    while ((replay_pos < replay_buf.size() || input_pos < input.size()) && !sink.is_stopped()) {
        if (state_ == State::body_tool) {
            if (replay_pos < replay_buf.size()) {
                const std::string_view rem(replay_buf.data() + replay_pos,
                                           replay_buf.size() - replay_pos);
                replay_pos = replay_buf.size();
                sink.on_tool_chunk(rem);
                if (sink.is_stopped()) return;
            }
            if (input_pos < input.size()) {
                const std::string_view rem = input.substr(input_pos);
                input_pos = input.size();
                sink.on_tool_chunk(rem);
            }
            return;
        }

        char piece_buf[4];
        std::size_t cp_len = 0;
        if (replay_pos < replay_buf.size()) {
            (void)decode_utf8_at(replay_buf, replay_pos, cp_len);
            std::memcpy(piece_buf, replay_buf.data() + replay_pos, cp_len);
            replay_pos += cp_len;
            if (replay_pos == replay_buf.size()) {
                replay_buf.clear();
                replay_pos = 0;
            }
        } else {
            (void)decode_utf8_at(input, input_pos, cp_len);
            std::memcpy(piece_buf, input.data() + input_pos, cp_len);
            input_pos += cp_len;
        }
        const std::string_view piece(piece_buf, cp_len);

        if (header_phase_ == HeaderPhase::idle) {
            if (try_start_candidate(piece, sink)) continue;
            if (state_ == State::after_tool) {
                flush_inter_turn_whitespace(sink);
                state_ = State::body_content;
                if (sink.is_stopped()) return;
            } else if (state_ == State::turn_start) {
                state_ = State::body_content;
            }
            emit_literal(piece, sink);
            continue;
        }

        const CandidateStep step = advance_candidate(piece);
        if (step == CandidateStep::committed) {
            commit_header(sink);
        } else if (step == CandidateStep::rejected) {
            emit_candidate_head_and_queue_replay(replay_buf, replay_pos, piece, sink);
        }
    }
}

void RecipientFramer::feed_token(int32_t token, const FrameSink& sink) {
    const FormatData& fmt = *fmt_;
    if (fmt.turn_close_id >= 0 && token == fmt.turn_close_id) {
        const std::string tail = sink.detok_flush();
        if (!tail.empty()) {
            feed(tail, sink);
            sink.drain_pending_text();
        }
        if (sink.is_stopped()) return;
        if (state_ == State::body_tool) {
            sink.on_tool_end();
        } else {
            if (!candidate_buf_.empty()) {
                const std::string leftover = std::move(candidate_buf_);
                clear_candidate();
                if (state_ == State::after_tool) {
                    flush_inter_turn_whitespace(sink);
                    state_ = State::body_content;
                } else if (state_ == State::turn_start) {
                    state_ = State::body_content;
                }
                if (!sink.is_stopped()) emit_literal(leftover, sink);
            }
            inter_turn_whitespace_.clear();
        }
        if (sink.is_stopped()) return;
        sink.on_body_end();
        state_ = State::turn_start;
        is_after_word_char_ = false;
        clear_candidate();
        inter_turn_whitespace_.clear();
        return;
    }

    if (fmt.message_sep_id >= 0 && token == fmt.message_sep_id) {
        if (state_ == State::body_tool) {
            const std::string decoded = sink.detok_push(token);
            if (!decoded.empty()) feed(decoded, sink);
            return;
        }
        const std::string tail = sink.detok_flush();
        if (!tail.empty()) {
            feed(tail, sink);
            sink.drain_pending_text();
        }
        if (sink.is_stopped()) return;
        if ((header_phase_ == HeaderPhase::recipient && recipient_bytes_ > 0) ||
            (header_phase_ == HeaderPhase::modifier_value && modifier_bytes_ > 0)) {
            commit_header(sink);
            return;
        }
        if (header_phase_ != HeaderPhase::idle) {
            std::string replay_buf;
            std::size_t replay_pos = 0;
            emit_candidate_head_and_queue_replay(replay_buf, replay_pos, {}, sink);
            if (!replay_buf.empty() && !sink.is_stopped()) scan_bytes(replay_buf, sink);
        }
        return;
    }

    if (fmt.tokenizer.is_special(token)) {
        if (state_ == State::body_tool) {
            if (fmt.tool_open_id >= 0 && token == fmt.tool_open_id &&
                fmt.effective_tool_framing() == ToolFraming::control_token_json) {
                const std::string tail = sink.detok_flush();
                if (!tail.empty()) {
                    feed(tail, sink);
                    sink.drain_pending_text();
                }
                if (sink.is_stopped()) return;
                sink.on_tool_end();
                if (sink.is_stopped()) return;
                sink.on_tool_begin(ToolFraming::control_token_json);
                return;
            }
            if ((fmt.tool_open_id >= 0 && token == fmt.tool_open_id) ||
                (fmt.tool_close_id >= 0 && token == fmt.tool_close_id)) {
                const std::string decoded = sink.detok_push(token);
                if (!decoded.empty()) feed(decoded, sink);
                return;
            }
        }
        return;
    }

    if (state_ == State::body_reasoning || sink.is_in_think_tag()) {
        sink.adjust_reasoning_tokens(1);
    }
    const std::string decoded = sink.detok_push(token);
    if (!decoded.empty()) feed(decoded, sink);
}

void RecipientFramer::feed(std::string_view chunk, const FrameSink& sink) {
    if (chunk.empty()) return;
    if (state_ == State::body_tool) {
        sink.on_tool_chunk(chunk);
        return;
    }
    scan_bytes(chunk, sink);
}

void RecipientFramer::flush(const FrameSink& sink) {
    const std::string tail = sink.detok_flush();
    if (!tail.empty()) {
        feed(tail, sink);
        sink.drain_pending_text();
    }
    if (sink.is_stopped()) return;
    if (state_ == State::body_tool) {
        sink.on_tool_end();
    } else if (!candidate_buf_.empty()) {
        const std::string leftover = std::move(candidate_buf_);
        clear_candidate();
        if (state_ == State::after_tool) {
            flush_inter_turn_whitespace(sink);
            state_ = State::body_content;
        } else if (state_ == State::turn_start) {
            state_ = State::body_content;
        }
        if (!sink.is_stopped()) emit_literal(leftover, sink);
    }
    clear_candidate();
    inter_turn_whitespace_.clear();
    if (!sink.is_stopped()) sink.on_body_end();
}

}  // namespace seppia::text::detail
