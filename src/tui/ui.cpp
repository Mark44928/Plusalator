#include "tui/ui.h"

#include <ftxui/component/event.hpp>
#include <ftxui/screen/color.hpp>

#include <algorithm>
#include <utility>
#include <vector>

namespace tui {
namespace {

// greenit palette — the REPL's default theme, mirrored here. Theme switching
// stays a REPL-only feature; the TUI ships one fixed palette.
ftxui::Color promptColor() { return ftxui::Color::RGB(123, 216, 143); }
ftxui::Color resultColor() { return ftxui::Color::RGB(201, 228, 206); }
ftxui::Color errorColor() { return ftxui::Color::RGB(192, 122, 110); }
ftxui::Color hintColor() { return ftxui::Color::RGB(120, 153, 127); }
ftxui::Color accentColor() { return ftxui::Color::RGB(99, 201, 168); }

// Transcript rendering budget (lines) and scroll granularity (entries). The
// budget keeps one frame bounded regardless of terminal height; taller
// windows simply show the same bottom slice.
constexpr size_t kTranscriptLineBudget = 18;
constexpr size_t kScrollAmount = 3;
constexpr int kVarsPaneWidth = 26;

size_t entryLines(const Entry& e) {
    size_t lines = 1; // the echoed input line
    if (!e.output.empty()) {
        lines += 1;
        for (char c : e.output) {
            if (c == '\n') ++lines;
        }
    }
    return lines;
}

std::vector<std::string> splitLines(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    while (true) {
        size_t nl = s.find('\n', start);
        if (nl == std::string::npos) {
            out.push_back(s.substr(start));
            break;
        }
        out.push_back(s.substr(start, nl - start));
        start = nl + 1;
    }
    return out;
}

ftxui::Element entryElement(const Entry& e) {
    ftxui::Elements lines;
    lines.push_back(ftxui::hbox({
        ftxui::text("➤ ") | ftxui::color(accentColor()) | ftxui::bold,
        ftxui::text(e.input) | ftxui::dim,
    }));
    for (const auto& line : splitLines(e.output)) {
        ftxui::Element out = ftxui::text("  " + line);
        lines.push_back(e.isError ? out | ftxui::color(errorColor())
                                  : out | ftxui::color(resultColor()));
    }
    return ftxui::vbox(std::move(lines));
}

} // namespace

Ui::Ui(Model& model) : model_(model) {
    ftxui::InputOption opt;
    opt.multiline = false; // single line: Return is handled by the root
    input_ = ftxui::Input(ftxui::StringRef(&model_.buffer()),
                          ftxui::StringRef("expression"), opt);
}

ftxui::Element Ui::render() {
    const std::vector<Entry>& entries = model_.entries();
    const size_t n = entries.size();

    ftxui::Elements transcript;
    if (n == 0) {
        transcript.push_back(ftxui::text("Type an expression and press Enter. `help` lists commands.")
                             | ftxui::dim | ftxui::color(hintColor()));
    } else {
        bool pinned = model_.followBottom() || model_.scroll() >= n;
        size_t used = 0;
        if (pinned) {
            // Show the newest entries that fit the budget.
            size_t i = n;
            while (i > 0 && used < kTranscriptLineBudget) {
                --i;
                used += entryLines(entries[i]);
            }
            for (; i < n; ++i) transcript.push_back(entryElement(entries[i]));
        } else {
            size_t start = std::min(model_.scroll(), n - 1);
            for (size_t i = start; i < n && used < kTranscriptLineBudget; ++i) {
                transcript.push_back(entryElement(entries[i]));
                used += entryLines(entries[i]);
            }
        }
    }

    std::string status = std::to_string(model_.varCount()) + " vars · "
                       + std::to_string(model_.funcCount()) + " funcs · "
                       + model_.angleName();

    ftxui::Element header = ftxui::hbox({
        ftxui::text("⟨ ") | ftxui::color(accentColor()) | ftxui::bold,
        ftxui::text("plusa") | ftxui::color(hintColor()) | ftxui::italic,
        ftxui::text(" ⟩  ") | ftxui::color(accentColor()) | ftxui::bold,
        ftxui::text("Plusalator TUI") | ftxui::bold | ftxui::color(promptColor()),
        ftxui::filler(),
        ftxui::text(status) | ftxui::dim,
    });

    ftxui::Element inputRow = ftxui::hbox({
        ftxui::text("⟨ ") | ftxui::color(accentColor()),
        ftxui::text("plusa") | ftxui::color(hintColor()) | ftxui::italic,
        ftxui::text(" ⟩ ➤ ") | ftxui::color(accentColor()) | ftxui::bold,
        input_->Render() | ftxui::flex,
    });

    ftxui::Elements varLines = {
        ftxui::text("variables") | ftxui::bold | ftxui::color(promptColor()),
        ftxui::separator(),
    };
    for (const auto& kv : model_.context().vars) {
        varLines.push_back(ftxui::hbox({
            ftxui::text(kv.first) | ftxui::color(promptColor()),
            ftxui::text(" = ") | ftxui::dim,
            ftxui::text(formatNumber(kv.second)) | ftxui::color(resultColor()),
        }));
    }

    return ftxui::vbox({
        header,
        ftxui::separator(),
        ftxui::hbox({
            ftxui::vbox(std::move(transcript)) | ftxui::flex,
            ftxui::vbox(std::move(varLines)) | ftxui::size(ftxui::WIDTH, ftxui::EQUAL, kVarsPaneWidth),
        }) | ftxui::flex,
        inputRow,
        ftxui::text("Enter eval · ↑/↓ history · Ctrl+U/D scroll · Ctrl+Q or Esc q quit · help")
            | ftxui::dim | ftxui::color(hintColor()),
    });
}

bool Ui::handleEvent(const ftxui::Event& event, const std::function<void()>& exitLoop) {
    using ftxui::Event;
    if (event == Event::CtrlQ) {
        quit(exitLoop);
        return true;
    }
    if (event == Event::Escape) {
        model_.pressEscape();
        return true;
    }
    if (model_.escPending()) {
        if (event.is_character()) {
            const std::string c = event.character();
            if (!c.empty() && model_.charAfterEscape(c[0])) quit(exitLoop);
            return true; // the chord swallows the character either way
        }
        model_.cancelEscape(); // arrows/Ctrl/... disarm the chord, then act normally
    }
    if (event == Event::Return) {
        model_.submit();
        return true;
    }
    if (event == Event::ArrowUp) {
        model_.historyUp();
        return true;
    }
    if (event == Event::ArrowDown) {
        model_.historyDown();
        return true;
    }
    if (event == Event::CtrlU || event == Event::PageUp) {
        model_.scrollUp(kScrollAmount);
        return true;
    }
    if (event == Event::CtrlD || event == Event::PageDown) {
        model_.scrollDown(kScrollAmount);
        return true;
    }
    return false;
}

void Ui::quit(const std::function<void()>& exitLoop) {
    model_.requestQuit();
    if (exitLoop) exitLoop();
}

ftxui::Component Ui::buildRoot(const std::function<void()>& exitLoop) {
    // The container must be the Renderer's first argument so its children
    // (the Input) receive events and focus; the renderer builds the visuals.
    ftxui::Component content = ftxui::Renderer(
        ftxui::Container::Vertical({ input_ }),
        [this] { return render(); });
    return ftxui::CatchEvent(content,
        [this, exitLoop](const ftxui::Event& event) { return handleEvent(event, exitLoop); });
}

} // namespace tui