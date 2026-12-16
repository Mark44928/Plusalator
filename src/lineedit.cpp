#include "lineedit.h"
#include <termios.h>
#include <unistd.h>
#include <stdio.h>
#include <fcntl.h>
#include <string>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <iostream>
#include <fstream>
#include <algorithm>
#include <cerrno>

enum {
    KEY_ENTER = 256,
    KEY_UP = 257,
    KEY_DOWN = 258,
    KEY_RIGHT = 259,
    KEY_LEFT = 260,
    KEY_HOME = 261,
    KEY_END = 262,
    KEY_DELETE = 263,
    KEY_BACKSPACE = 264,
    KEY_CTRL_C = 265,
    KEY_CTRL_D = 266,
    KEY_CTRL_U = 267,
    KEY_CTRL_K = 268,
    KEY_CTRL_A = 269,
    KEY_CTRL_E = 270,
    KEY_CTRL_L = 271,
    KEY_CTRL_F = 272,
    KEY_PASTE = 273,
    KEY_IGNORE = 274,
    KEY_EOF = -1
};

LineEditor::LineEditor() : isTty_(isatty(STDIN_FILENO) != 0) {
    char* home = getenv("HOME");
    histPath_ = (home ? home : std::string(".")) + "/.plusalator_history";
    tcgetattr(STDIN_FILENO, &origTty_);
    loadHistory();
}

LineEditor::~LineEditor() {
    leaveRaw();
    saveHistory();
}

void LineEditor::loadHistory() {
    history_.clear();
    // std::getline, not fgets: a fixed 4096 buffer would split longer entries
    // into two bogus history lines.
    std::ifstream f(histPath_);
    if (!f) return;
    std::string raw;
    while (std::getline(f, raw)) {
        while (!raw.empty() && (raw.back() == '\n' || raw.back() == '\r')) raw.pop_back();
        if (raw.empty()) continue;
        // History lines are echoed to the terminal; drop control bytes so a
        // planted escape sequence can't drive the display.
        std::string clean;
        clean.reserve(raw.size());
        for (char ch : raw) {
            unsigned char c = (unsigned char)ch;
            if (c >= 32 && c != 127) clean += (char)c;
        }
        if (!clean.empty()) history_.push_back(clean);
    }
    while (history_.size() > 200) history_.erase(history_.begin());
}

void LineEditor::saveHistory() {
    // Temp file next to the destination (unique via mkstemp) + rename(2):
    // never follows a pre-planted symlink at the fixed path, always the
    // same filesystem, mode 0600 (mkstemp default) since the file may hold
    // sensitive input.
    std::string tmp = histPath_ + ".tmp.XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0) return;
    FILE* f = fdopen(fd, "w");
    if (!f) { close(fd); unlink(tmp.c_str()); return; }
    size_t start = history_.size() > 200 ? history_.size() - 200 : 0;
    for (size_t i = start; i < history_.size(); i++)
        fprintf(f, "%s\n", history_[i].c_str());
    fclose(f);
    if (rename(tmp.c_str(), histPath_.c_str()) != 0)
        remove(tmp.c_str());
}

void LineEditor::addHistory(const std::string& line) {
    if (line.empty()) return;
    if (!history_.empty() && history_.back() == line) return;
    history_.push_back(line);
    while (history_.size() > 200) history_.erase(history_.begin());
    saveHistory();
}

int LineEditor::termWidth() {
    struct winsize w;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_col > 0) return (int)w.ws_col;
    return 80;
}

// UTF-8 editing helpers. The editor tracks byte offsets, but A) backspace,
// delete and arrows must move by whole sequences, or the buffer ends up with
// orphan continuation bytes, and B) terminal cell counts (lead bytes), not
// bytes, or the cursor lands on the wrong cell for non-ASCII input.
static size_t u8BackLen(const std::string& s, size_t end) {
    if (end == 0) return 0;
    size_t i = end - 1;
    while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) --i;
    return end - i;
}
static size_t u8FwdLen(const std::string& s, size_t start) {
    if (start >= s.size()) return 0;
    unsigned char c = static_cast<unsigned char>(s[start]);
    size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
    return std::min(len, s.size() - start);
}

// Terminal columns, not codepoints: CJK/emoji occupy two cells and combining
// marks occupy none. A locale-based wcwidth() is unavailable here (main never
// calls setlocale), so cover the block ranges terminals render as wide/zero.
static size_t u8CellWidth(const std::string& s, size_t start, size_t len) {
    unsigned char c = static_cast<unsigned char>(s[start]);
    unsigned cp = c;
    if (len == 2) cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[start + 1]) & 0x3Fu);
    else if (len == 3) cp = ((c & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[start + 1]) & 0x3Fu) << 6) | (static_cast<unsigned char>(s[start + 2]) & 0x3Fu);
    else if (len == 4) cp = ((c & 0x07u) << 18) | ((static_cast<unsigned char>(s[start + 1]) & 0x3Fu) << 12) | ((static_cast<unsigned char>(s[start + 2]) & 0x3Fu) << 6) | (static_cast<unsigned char>(s[start + 3]) & 0x3Fu);
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
        (cp >= 0xFE20 && cp <= 0xFE2F) || cp == 0x200D ||
        (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0xE0100 && cp <= 0xE01EF))
        return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) || cp == 0x2329 || cp == 0x232A ||
        (cp >= 0x2E80 && cp <= 0xA4CF && cp != 0x303F) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) || (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) || (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1FAFF) || (cp >= 0x20000 && cp <= 0x3FFFD))
        return 2;
    return 1;
}

size_t LineEditor::visibleLen(const std::string& s) {
    size_t n = 0;
    for (size_t i = 0; i < s.size(); ) {
        if (s[i] == '\033' && i + 1 < s.size() && s[i + 1] == '[') {
            i += 2;
            while (i < s.size() && !((unsigned char)s[i] >= 0x40 && (unsigned char)s[i] <= 0x7e)) i++;
            if (i < s.size()) i++;
            continue;
        }
        size_t len = u8FwdLen(s, i);
        n += u8CellWidth(s, i, len);
        i += len;
    }
    return n;
}

size_t LineEditor::cellsBefore(const std::string& s, size_t end) {
    if (end > s.size()) end = s.size();
    // Snap back to a sequence lead byte so a column that lands mid-sequence
    // still counts whole characters.
    if (end < s.size()) {
        while (end > 0 && ((static_cast<unsigned char>(s[end]) & 0xC0) == 0x80)) --end;
    }
    size_t cells = 0;
    for (size_t i = 0; i < end; ) {
        size_t len = u8FwdLen(s, i);
        cells += u8CellWidth(s, i, len);
        i += len;
    }
    return cells;
}

void LineEditor::enterRaw() {
    if (!isTty_) return;
    struct termios raw = origTty_;
    // ISIG off: Ctrl+C must arrive as byte 0x03 so the editor can clear the
    // buffer (REPL law) instead of the kernel killing the process. An external
    // `kill -INT` still works — main.cpp installs a handler that resumes the loop.
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_iflag &= ~(ICRNL | INLCR | IGNCR | IXON | IXOFF);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    ttyRaw_ = true;
    fputs("\033[?2004h", stdout);
    fflush(stdout);
}

void LineEditor::leaveRaw() {
    if (!ttyRaw_) return;
    fputs("\033[?2004l", stdout);
    fflush(stdout);
    tcsetattr(STDIN_FILENO, TCSANOW, &origTty_);
    ttyRaw_ = false;
}

std::string LineEditor::ghostSuffix(const std::string& buf) const {
    // most recent history entry that starts with buf and is longer than buf
    for (int i = (int)history_.size() - 1; i >= 0; i--) {
        if (hasPrefix(history_[i], buf) && history_[i].size() > buf.size())
            return history_[i].substr(buf.size());
    }
    return "";
}

bool LineEditor::hasPrefix(const std::string& entry, const std::string& prefix) {
    if (prefix.size() > entry.size()) return false;
    return entry.compare(0, prefix.size(), prefix) == 0;
}

void LineEditor::redraw(const std::string& prompt, const std::string& buf, size_t cur) {
    std::string out;
    out.reserve(prompt.size() + buf.size() + rightStatus_.size() + 64);
    out += "\r";

    const bool useTransient = transient_ && !transientPrompt_.empty();
    const std::string& showPrompt = useTransient ? transientPrompt_ : prompt;

    // Clear the orphan short rule line above when leaving the transient state.
    if (wasTransient_ && !useTransient) {
        out += "\033[1A\033[K\033[1B";
    }

    if (useTransient) {
        // Short dim rule above the transient prompt line.
        out += "\033[K";
        out += "\033[1A";           // move up one line
        out += "\033[K";            // clear it
        out += "\033[2m";
        {
            int w = termWidth();
            std::string rule;
            rule.reserve((size_t)w > 0 ? (size_t)w : 80);
            for (int i = 0; i < w; i++) rule += "─";
            out += rule;
        }
        out += "\033[0m";
        out += "\033[1B";           // move back down
        out += "\r\033[K";          // clear current line
    } else {
        out += "\033[K";
    }
    out += showPrompt;
    out += buf;

    size_t ghostCells = 0;
    if (cur == buf.size() && !buf.empty()) {
        std::string suf = ghostSuffix(buf);
        if (!suf.empty()) {
            out += "\033[2m";
            out += suf;
            out += "\033[0m";
            ghostCells = visibleLen(suf);
        }
    }

    // position cursor at end of the typed buffer (before the ghost)
    if (ghostCells > 0) {
        char tmp[32];
        snprintf(tmp, sizeof tmp, "\033[%zuD", ghostCells);
        out += tmp;
    }

    // right-aligned, dim status line via save-cursor / column / restore
    if (!rightStatus_.empty()) {
        size_t slen = visibleLen(rightStatus_);
        int w = termWidth();
        int col = (int)w - (int)slen;
        if (col < 0) col = 0;
        out += "\033[s"; // save cursor
        {
            char tmp[32];
            snprintf(tmp, sizeof tmp, "\033[%dG", col + 1);
            out += tmp;
        }
        out += "\033[2m";
        out += rightStatus_;
        out += "\033[0m";
        out += "\033[u"; // restore cursor
    }

    size_t left = visibleLen(buf) - visibleLen(buf.substr(0, cur));
    if (left > 0) {
        char tmp[32];
        snprintf(tmp, sizeof tmp, "\033[%zuD", left);
        out += tmp;
    }

    fputs(out.c_str(), stdout);
    fflush(stdout);
}

// A read() that survives EINTR: an external SIGINT (kill -INT) must resume
// the editor, not look like EOF (REPL law: signals never exit the loop —
// main.cpp's handler sets a flag the REPL consumes between lines).
static bool readByte(char& b) {
    ssize_t r;
    do { r = read(STDIN_FILENO, &b, 1); } while (r < 0 && errno == EINTR);
    return r == 1;
}

int LineEditor::readKey(std::string& text) {
    text.clear();
    char b;
    if (!readByte(b)) return KEY_EOF;
    if (b != 0x1b) {
        if (b == 0x03) return KEY_CTRL_C;
        if (b == 0x04) return KEY_CTRL_D;
        if (b == 0x0a || b == 0x0d) return KEY_ENTER;
        if (b == 0x7f) return KEY_BACKSPACE;
        if (b == 0x01) return KEY_CTRL_A;
        if (b == 0x05) return KEY_CTRL_E;
        if (b == 0x15) return KEY_CTRL_U;
        if (b == 0x0b) return KEY_CTRL_K;
        if (b == 0x0c) return KEY_CTRL_L;
        if (b == 0x06) return KEY_CTRL_F;
        if (b == 0x09) return KEY_IGNORE;
        if (b < 0x20) return KEY_IGNORE;
        return (int)(unsigned char)b;
    }
    // A lone ESC must not hang the editor: wait at most 120 ms for the rest of
    // an escape sequence, otherwise treat the ESC as a standalone keystroke.
    {
        struct pollfd pfd{STDIN_FILENO, POLLIN, 0};
        // EINTR (external SIGINT) or timeout: ignore this keystroke, never EOF.
        if (poll(&pfd, 1, 120) <= 0) return KEY_IGNORE;
    }
    if (!readByte(b)) return KEY_IGNORE;
    if (b != '[') return KEY_IGNORE;
    std::string params;
    while (true) {
        if (!readByte(b)) return KEY_IGNORE;
        if (b >= 0x40 && b <= 0x7E) {
            if (b == 'A') return KEY_UP;
            if (b == 'B') return KEY_DOWN;
            if (b == 'C') return KEY_RIGHT;
            if (b == 'D') return KEY_LEFT;
            if (b == 'H') return KEY_HOME;
            if (b == 'F') return KEY_END;
            if (b == '~') {
                if (params == "1" || params == "7") return KEY_HOME;
                if (params == "4" || params == "8") return KEY_END;
                if (params == "3") return KEY_DELETE;
                if (params == "200") {
                    std::string collected;
                    while (true) {
                        char c;
                        if (!readByte(c)) break;
                        if (c == 0x1b) {
                            char b2;
                            if (!readByte(b2)) break;
                            if (b2 == '[') {
                                std::string p2;
                                while (true) {
                                    if (!readByte(b2)) break;
                                    if (b2 >= 0x40 && b2 <= 0x7E) {
                                        if (b2 == '~' && p2 == "201") {
                                            text = collected;
                                            return KEY_PASTE;
                                        }
                                        break;
                                    }
                                    p2 += b2;
                                }
                            }
                            // Echoed with the buffer, so drop them like loadHistory() does.
                            continue;
                        }
                        if (c >= 0x20 && c != 0x7f) collected += c;
                    }
                    text = collected;
                    return KEY_PASTE;
                }
            }
            return KEY_IGNORE;
        }
        params += b;
    }
}

void LineEditor::historyUp(std::string& buf, size_t& cur) {
    if (histIndex_ == -1) {
        navPrefix_ = buf;
        histIndex_ = (int)history_.size();
    }
    int found = -1;
    for (int i = histIndex_ - 1; i >= 0; i--) {
        if (hasPrefix(history_[i], navPrefix_)) { found = i; break; }
    }
    if (found >= 0) {
        buf = history_[found];
        cur = buf.size();
        histIndex_ = found;
    }
}

void LineEditor::historyDown(std::string& buf, size_t& cur) {
    if (histIndex_ == -1) return;
    int found = -1;
    for (int i = histIndex_ + 1; i < (int)history_.size(); i++) {
        if (hasPrefix(history_[i], navPrefix_)) { found = i; break; }
    }
    if (found >= 0) {
        buf = history_[found];
        cur = buf.size();
        histIndex_ = found;
    } else {
        buf = navPrefix_;
        cur = buf.size();
        histIndex_ = -1;
    }
}

void LineEditor::insertChar(std::string& buf, size_t& cur, char c) {
    buf.insert(cur, 1, c);
    cur++;
}

void LineEditor::insertStr(std::string& buf, size_t& cur, const std::string& s) {
    buf.insert(cur, s);
    cur += s.size();
}

bool LineEditor::edit(std::string& out, const std::string& prompt) {
    out.clear();
    if (!isTty_) {
        std::cout << prompt << std::flush;
        std::string line;
        if (!std::getline(std::cin, line)) return false;
        out = line;
        if (!out.empty()) addHistory(out);
        return true;
    }

    enterRaw();
    std::string buf;
    size_t cur = 0;
    histIndex_ = -1;
    transient_ = false;
    wasTransient_ = false;
    bool submitted = false;
    bool quit = false;

    redraw(prompt, buf, cur);

    while (true) {
        std::string pasteText;
        int key = readKey(pasteText);

        if (key == KEY_EOF) { quit = true; break; }
        if (key == KEY_IGNORE) continue;

        if (key >= 256) {
            switch (key) {
                case KEY_ENTER: {
                    submitted = true;
                    goto done;
                }
                case KEY_CTRL_C: {
                    buf.clear();
                    cur = 0;
                    histIndex_ = -1;
                    transient_ = true;
                    wasTransient_ = true;
                    redraw(prompt, buf, cur);
                    break;
                }
                case KEY_CTRL_D: {
                    if (buf.empty()) { quit = true; goto done; }
                    if (cur < buf.size()) buf.erase(cur, u8FwdLen(buf, cur));
                    histIndex_ = -1;
                    redraw(prompt, buf, cur);
                    break;
                }
                case KEY_CTRL_U: {
                    buf.erase(0, cur);
                    cur = 0;
                    histIndex_ = -1;
                    redraw(prompt, buf, cur);
                    break;
                }
                case KEY_CTRL_K: {
                    buf.erase(cur);
                    histIndex_ = -1;
                    redraw(prompt, buf, cur);
                    break;
                }
                case KEY_CTRL_A: { cur = 0; redraw(prompt, buf, cur); break; }
                case KEY_CTRL_E: { cur = buf.size(); redraw(prompt, buf, cur); break; }
                case KEY_CTRL_L: {
                    transient_ = false;
                    fputs("\033[2J\033[H", stdout);
                    fflush(stdout);
                    redraw(prompt, buf, cur);
                    break;
                }
                case KEY_CTRL_F: {
                    // accept ghost if at end
                    if (cur == buf.size() && !buf.empty()) {
                        std::string suf = ghostSuffix(buf);
                        if (!suf.empty()) { insertStr(buf, cur, suf); }
                    }
                    redraw(prompt, buf, cur);
                    break;
                }
                case KEY_UP: { historyUp(buf, cur); redraw(prompt, buf, cur); break; }
                case KEY_DOWN: { historyDown(buf, cur); redraw(prompt, buf, cur); break; }
                case KEY_LEFT: {
                    if (cur > 0) cur -= u8BackLen(buf, cur);
                    histIndex_ = -1;
                    redraw(prompt, buf, cur);
                    break;
                }
                case KEY_RIGHT: {
                    if (cur == buf.size() && !buf.empty()) {
                        std::string suf = ghostSuffix(buf);
                        if (!suf.empty()) { insertStr(buf, cur, suf); redraw(prompt, buf, cur); break; }
                    }
                    if (cur < buf.size()) cur += u8FwdLen(buf, cur);
                    histIndex_ = -1;
                    redraw(prompt, buf, cur);
                    break;
                }
                case KEY_HOME: { cur = 0; histIndex_ = -1; redraw(prompt, buf, cur); break; }
                case KEY_END: { cur = buf.size(); histIndex_ = -1; redraw(prompt, buf, cur); break; }
                case KEY_DELETE: { if (cur < buf.size()) buf.erase(cur, u8FwdLen(buf, cur)); histIndex_ = -1; redraw(prompt, buf, cur); break; }
                case KEY_BACKSPACE: { if (cur > 0) { size_t l = u8BackLen(buf, cur); buf.erase(cur - l, l); cur -= l; } histIndex_ = -1; redraw(prompt, buf, cur); break; }
                case KEY_PASTE: {
                    histIndex_ = -1;
                    insertStr(buf, cur, pasteText);
                    redraw(prompt, buf, cur);
                    break;
                }
            }
        } else {
            transient_ = false;
            histIndex_ = -1;
            insertChar(buf, cur, (char)key);
            redraw(prompt, buf, cur);
        }
        wasTransient_ = transient_;
    }

done:
    leaveRaw();
    if (submitted) {
        out = buf;
        if (!out.empty()) addHistory(out);
    }
    return !quit;
}
