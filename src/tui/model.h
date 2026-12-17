#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "calc.h"
#include "lineedit.h"

namespace tui {

// One submitted line and its rendered outcome for the transcript pane.
// On success `output` is "= <value>"; on error it is the caret line
// (spaces + '^' aligned under the input) followed by "\n" + message,
// mirroring the REPL's caret-style diagnostics.
struct Entry {
    std::string input;
    std::string output;
    bool isError = false;
};

// Pure state behind the TUI screen: input buffer, in-memory session history,
// transcript, scroll position, quit / escape-chord flags, and the engine
// Context (variables, user functions, angle unit, ans). Every operation here
// is testable without FTXUI and without a terminal.
class Model {
public:
    Model();

    // --- input buffer (the FTXUI Input component edits this in place) ---
    std::string& buffer() { return buffer_; }
    const std::string& buffer() const { return buffer_; }
    void setText(std::string s) { buffer_ = std::move(s); }
    void insertChar(char c) { buffer_ += c; }
    void backspace() { if (!buffer_.empty()) buffer_.pop_back(); }
    void clearBuffer() { buffer_.clear(); }

    // --- submit: eval or dispatch the buffer like the REPL does ---
    // Empty lines are no-ops; whitespace/";"-only lines are silent no-ops
    // (no fabricated "= 0"); every non-empty line joins session history.
    void submit();

    // --- session history (in-memory; the REPL's file-backed history lives
    // in the stdlib line editor and stays out of the TUI) ---
    const std::vector<std::string>& history() const { return history_; }
    void historyUp();
    void historyDown();

    // --- transcript ---
    const std::vector<Entry>& entries() const { return entries_; }
    void clearTranscript();
    // Viewport movement in entries (not lines). Appends keep following the
    // bottom while pinned; scrolling down past the last entry re-pins.
    void scrollUp(size_t amount);
    void scrollDown(size_t amount);
    size_t scroll() const { return scroll_; }
    bool followBottom() const { return followBottom_; }

    // --- quit + escape chord (Ctrl+Q and Esc-then-q) ---
    bool quitRequested() const { return quit_; }
    void requestQuit() { quit_ = true; }
    void pressEscape(); // arm the chord; a second Escape disarms
    bool escPending() const { return escPending_; }
    // Any non-chord event (arrows, Ctrl keys, ...) disarms the chord without
    // acting on it.
    void cancelEscape() { escPending_ = false; }
    // True when the character completed the quit chord ("q" after Escape).
    // Any other character cancels the chord and returns false.
    bool charAfterEscape(char c);

    // --- engine bridge ---
    Context& context() { return ctx_; }
    const Context& context() const { return ctx_; }
    size_t varCount() const { return ctx_.vars.size(); }
    size_t funcCount() const { return ctx_.funcs.size(); }
    std::string angleName() const;

private:
    void appendEntry(const Entry& e);
    void appendOutput(const std::string& input, std::string output, bool isError);
    void evalOrDispatch(const std::string& line);

    Context ctx_;
    std::string buffer_;
    std::vector<std::string> history_;
    size_t histPos_ = 0; // history_.size() means "fresh line"
    std::string draft_;  // buffer saved when recall starts
    std::vector<Entry> entries_;
    size_t scroll_ = 0; // top visible entry; == entries_.size() when pinned
    bool followBottom_ = true;
    bool quit_ = false;
    bool escPending_ = false;
};

} // namespace tui