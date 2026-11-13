#include "render.hpp"
#include <cstdlib>
#include <iostream>
#include <string>
#include <unistd.h>

namespace prompt::ai {

namespace {

constexpr std::string_view kDim = "\x1b[2m";
constexpr std::string_view kBold = "\x1b[1m";
constexpr std::string_view kUnderline = "\x1b[4m";
constexpr std::string_view kCyan = "\x1b[36m";
constexpr std::string_view kReset = "\x1b[0m";

bool stdout_is_tty() { return ::isatty(STDOUT_FILENO) != 0; }
bool stderr_is_tty() { return ::isatty(STDERR_FILENO) != 0; }

std::string replace_all(std::string text, std::string_view needle, std::string_view replacement) {
    std::size_t position = 0;
    while ((position = text.find(needle, position)) != std::string::npos) {
        text.replace(position, needle.size(), replacement);
        position += replacement.size();
    }
    return text;
}

} // namespace

renderer::renderer(render_options const& options)
    : renderer(
          options,
          [](std::string_view chunk) {
              std::cout.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
              std::cout.flush();
          },
          [](std::string_view chunk) {
              std::cerr.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
              std::cerr.flush();
          }) {}

renderer::renderer(render_options const& options, writer out, writer err)
    : options_(options), out_(std::move(out)), err_(std::move(err)) {
    tty_ = options_.force_tty || stdout_is_tty();
    err_tty_ = options_.force_tty || stderr_is_tty();
    if (std::getenv("NO_COLOR") != nullptr) options_.color = false;
    options_.color = options_.color && tty_;
}

void renderer::write_out(std::string_view chunk) {
    if (out_) out_(chunk);
}

void renderer::write_err(std::string_view chunk) {
    if (err_) err_(chunk);
}

void renderer::handle(stream_event const& event) {
    switch (event.kind) {
    case event_kind::text:
        text_ += event.text;
        emit_text(event.text);
        break;
    case event_kind::thinking:
        thinking_ += event.text;
        emit_thinking(event.text);
        break;
    case event_kind::tool_call:
        emit_tool(event);
        break;
    case event_kind::usage:
        if (event.data.is_object()) {
            bool first = true;
            for (auto const& [key, value] : event.data.items()) {
                if (value.is_null()) continue;
                if (!first) usage_ += ", ";
                first = false;
                usage_ += key + "=" + (value.is_string() ? value.get<std::string>() : value.dump());
            }
        }
        break;
    case event_kind::error:
        error_ = event.text;
        write_err(std::string(options_.color ? kDim : "") + "error: " + std::string(options_.color ? kReset : "") +
                  event.text + "\n");
        break;
    case event_kind::done:
    case event_kind::raw:
        break;
    }
}

void renderer::emit_text(std::string_view chunk) {
    if (!tty_ || options_.raw) {
        write_out(chunk);
        return;
    }
    line_buffer_.append(chunk);
    flush_line();
}

void renderer::flush_line() {
    for (;;) {
        auto const newline = line_buffer_.find('\n');
        if (newline == std::string::npos) break;
        std::string line = line_buffer_.substr(0, newline + 1);
        line_buffer_.erase(0, newline + 1);
        write_out(style_line(line));
    }
}

std::string renderer::style_line(std::string_view line) {
    std::string text(line);
    bool const newline = !text.empty() && text.back() == '\n';
    if (newline) text.pop_back();

    if (text.starts_with("```")) {
        in_code_fence_ = !in_code_fence_;
        if (options_.color) return std::string(kDim) + text + kReset + (newline ? "\n" : "");
        return text + (newline ? "\n" : "");
    }
    if (in_code_fence_) {
        if (options_.color) return std::string(kCyan) + text + kReset + (newline ? "\n" : "");
        return text + (newline ? "\n" : "");
    }
    if (options_.color) {
        if (text.starts_with('#')) {
            std::size_t start = text.find_first_not_of('#');
            std::string heading = start == std::string::npos ? std::string{} : text.substr(start);
            text = std::string(kBold) + std::string(kUnderline) + heading + kReset;
        } else {
            text = replace_all(std::move(text), "**", kBold);
            text = replace_all(std::move(text), "`", kCyan);
        }
    }
    return text + (newline ? "\n" : "");
}

void renderer::emit_thinking(std::string_view chunk) {
    if (!options_.show_thinking) return;
    std::string const prefix = (options_.color && err_tty_ && !emitted_thinking_) ? "💭 " : "";
    emitted_thinking_ = true;
    if (options_.color && err_tty_) {
        write_err(std::string(kDim) + prefix + std::string(chunk) + kReset);
    } else {
        write_err(prefix + std::string(chunk));
    }
}

void renderer::emit_tool(stream_event const& event) {
    if (!event.status.empty() && event.status != "start" && event.args.empty()) return;
    std::string const label = event.name.empty() ? "tool" : event.name;
    std::string const note = "⚙ " + label + " (" + (event.status.empty() ? "running" : event.status) + ")";
    tool_notes_ += note;
    tool_notes_ += '\n';
    if (options_.color && err_tty_) {
        write_err(std::string(kDim) + note + kReset + "\n");
    } else {
        write_err(note + "\n");
    }
}

void renderer::write_debug(stream_event const& event) {
    if (!options_.debug || event.kind != event_kind::raw || event.text.empty()) return;
    write_err("[raw] " + event.text + "\n");
}

std::string renderer::finish() {
    if (!line_buffer_.empty()) {
        write_out(style_line(line_buffer_));
        line_buffer_.clear();
    }
    if (!text_.empty() && text_.back() != '\n') {
        write_out("\n");
    }
    if (!options_.raw && options_.show_thinking && !thinking_.empty() && thinking_.back() != '\n') write_err("\n");
    if (!usage_.empty()) {
        std::string const line = "[usage] " + usage_ + "\n";
        if (options_.color && err_tty_) write_err(std::string(kDim) + line + kReset);
        else
            write_err(line);
    }
    return error_;
}

} // namespace prompt::ai
