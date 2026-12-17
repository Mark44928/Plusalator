#include "tui/model.h"

#include <algorithm>
#include <map>
#include <set>

namespace tui {

namespace {

// Commands that take no argument. Like the REPL's noArgCmds set, a no-arg
// command followed by extra text is NOT swallowed as a command — the whole
// line evaluates as an expression instead ("vars x" is an expression, not
// `vars` with junk after it). `del` is the one argument-taking command here.
const std::set<std::string> kNoArgCommands = {
    "help", "vars", "funcs", "builtins", "clear", "reset",
    "deg", "rad", "grad", "quit", "exit", "q",
};

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t");
    return s.substr(a, b - a + 1);
}

std::string caretLine(const std::string& input, size_t col) {
    if (col < 1) col = 1;
    if (col > input.size() + 1) col = input.size() + 1;
    // Parser columns count bytes; the transcript renders UTF-8, so the caret
    // must count terminal cells (same conversion main.cpp applies).
    std::string out(LineEditor::cellsBefore(input, col - 1), ' ');
    out += '^';
    return out;
}

// Wrap "name/arity" builtin names into fixed-width rows so the transcript
// stays readable without knowing the live terminal width.
std::string formatBuiltins() {
    auto table = builtinFunctionTable();
    std::vector<std::string> names;
    names.reserve(table.size());
    for (const auto& kv : table)
        names.push_back(kv.first + (kv.second < 0 ? "/1+" : "/" + std::to_string(kv.second)));
    std::sort(names.begin(), names.end());
    std::string out;
    int used = 0;
    for (const auto& n : names) {
        if (!out.empty() && used + (int)n.size() + 2 > 64) { out += "\n"; used = 0; }
        if (used) out += "  ";
        out += n;
        used += (int)n.size() + 2;
    }
    return std::to_string(names.size()) + " built-in functions\n" + out;
}

std::string formatVars(const Context& ctx) {
    if (ctx.vars.empty()) return "(no variables)";
    std::string out;
    for (const auto& kv : ctx.vars) out += kv.first + " = " + formatNumber(kv.second) + "\n";
    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

std::string formatFuncs(const Context& ctx) {
    if (ctx.funcs.empty()) return "(no user functions)";
    std::string out;
    for (const auto& kv : ctx.funcs) {
        out += kv.first + "(";
        for (size_t i = 0; i < kv.second.params.size(); i++) {
            if (i) out += ", ";
            out += kv.second.params[i];
        }
        out += ")\n";
    }
    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

const char* kHelpText =
    "Plusalator TUI - keys and commands\n"
    "  Enter             evaluate the line\n"
    "  Up / Down         recall session history\n"
    "  Ctrl+Q            quit   (also: Esc then q)\n"
    "  Ctrl+U / Ctrl+D   scroll the transcript\n"
    "Commands\n"
    "  <expr>            evaluate (full engine: vars, functions, %)\n"
    "  x = <expr>        assign a variable\n"
    "  f(x) = <expr>     define a user function\n"
    "  vars              list variables        funcs   list user functions\n"
    "  builtins          list built-in fns     clear   clear transcript\n"
    "  del <name>        delete var/func       reset   clear user state\n"
    "  deg rad grad      angle unit for trig   help    this text\n"
    "  quit exit q       leave the TUI\n"
    "REPL-only (not in the TUI): plot, table, stats, units, bench, memory\n"
    "(ms/mr/m+/m-/mc), mode (radix), theme/settings, export, constants,\n"
    "primes, factorize.";

} // namespace

Model::Model() = default;

std::string Model::angleName() const {
    switch (ctx_.angle) {
        case Context::Angle::DEG: return "deg";
        case Context::Angle::GRAD: return "grad";
        default: return "rad";
    }
}

void Model::submit() {
    std::string line = buffer_;
    buffer_.clear();
    if (line.empty()) {
        // An empty Enter still leaves recall mode: the next press starts
        // from a fresh line again.
        histPos_ = history_.size();
        draft_.clear();
        return;
    }
    history_.push_back(line);
    histPos_ = history_.size(); // fresh-line position, AFTER the push
    draft_.clear();
    if (!hasStatements(line)) return; // ";" / whitespace-only: silent no-op
    evalOrDispatch(line);
}

void Model::historyUp() {
    if (history_.empty()) return;
    if (histPos_ == history_.size()) {
        draft_ = buffer_;
        histPos_ = history_.size() - 1;
    } else if (histPos_ > 0) {
        --histPos_;
    } else {
        return; // already at the oldest entry
    }
    buffer_ = history_[histPos_];
}

void Model::historyDown() {
    if (histPos_ == history_.size()) return; // already on the fresh line
    ++histPos_;
    buffer_ = (histPos_ == history_.size()) ? draft_ : history_[histPos_];
}

void Model::clearTranscript() {
    entries_.clear();
    scroll_ = 0;
    followBottom_ = true;
}

void Model::scrollUp(size_t amount) {
    followBottom_ = false;
    scroll_ = (scroll_ > amount) ? scroll_ - amount : 0;
}

void Model::scrollDown(size_t amount) {
    scroll_ += amount;
    if (scroll_ >= entries_.size()) {
        scroll_ = entries_.size();
        followBottom_ = true;
    }
}

void Model::pressEscape() {
    escPending_ = !escPending_; // Escape twice disarms the chord
}

bool Model::charAfterEscape(char c) {
    escPending_ = false;
    if (c == 'q') {
        quit_ = true;
        return true;
    }
    return false;
}

void Model::appendEntry(const Entry& e) {
    entries_.push_back(e);
    if (followBottom_) scroll_ = entries_.size();
}

void Model::appendOutput(const std::string& input, std::string output, bool isError) {
    appendEntry(Entry{input, std::move(output), isError});
}

void Model::evalOrDispatch(const std::string& line) {
    std::string trimmed = trim(line);
    size_t sp = trimmed.find_first_of(" \t");
    std::string cmd = (sp == std::string::npos) ? trimmed : trimmed.substr(0, sp);
    std::string arg = (sp == std::string::npos) ? "" : trim(trimmed.substr(sp + 1));
    if (!arg.empty() && kNoArgCommands.count(cmd)) cmd = "\x01expr"; // sentinel

    if (cmd == "quit" || cmd == "exit" || cmd == "q") {
        requestQuit();
        return;
    }
    if (cmd == "help") {
        appendOutput(line, kHelpText, false);
        return;
    }
    if (cmd == "vars") {
        appendOutput(line, formatVars(ctx_), false);
        return;
    }
    if (cmd == "funcs") {
        appendOutput(line, formatFuncs(ctx_), false);
        return;
    }
    if (cmd == "builtins") {
        appendOutput(line, formatBuiltins(), false);
        return;
    }
    if (cmd == "clear") {
        clearTranscript();
        return;
    }
    if (cmd == "reset") {
        // Mirror the REPL reset: builtins stay (ans back to 0), user state goes.
        for (auto it = ctx_.vars.begin(); it != ctx_.vars.end();) {
            if (ctx_.isBuiltin(it->first)) {
                if (it->first == "ans") it->second = 0.0;
                ++it;
            } else {
                it = ctx_.vars.erase(it);
            }
        }
        ctx_.funcs.clear();
        appendOutput(line, "state reset", false);
        return;
    }
    if (cmd == "del") {
        if (arg.empty()) {
            appendOutput(line, "usage: del <name>", true);
        } else if (ctx_.isBuiltin(arg)) {
            appendOutput(line, "cannot delete built-in: " + arg, true);
        } else if (ctx_.vars.erase(arg)) {
            appendOutput(line, "deleted variable: " + arg, false);
        } else if (ctx_.funcs.erase(arg)) {
            appendOutput(line, "deleted function: " + arg, false);
        } else {
            appendOutput(line, "no such variable or function: " + arg, true);
        }
        return;
    }
    if (cmd == "deg" || cmd == "rad" || cmd == "grad") {
        if (cmd == "deg") ctx_.angle = Context::Angle::DEG;
        else if (cmd == "grad") ctx_.angle = Context::Angle::GRAD;
        else ctx_.angle = Context::Angle::RAD;
        appendOutput(line, "angle unit: " + angleName() + " (trig + inverse trig follow it)", false);
        return;
    }

    // Expression path — the exact entry point the REPL uses.
    try {
        double result = evalLine(line, ctx_);
        appendOutput(line, "= " + formatNumber(result), false);
    } catch (const CalcError& err) {
        appendOutput(line, caretLine(line, err.col) + "\n" + err.msg, true);
    } catch (const std::exception& err) {
        appendOutput(line, err.what(), true);
    }
}

} // namespace tui