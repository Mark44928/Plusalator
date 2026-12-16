#include "calc.h"
#include "lineedit.h"
#include "banner.h"
#include <iomanip>
#include <iostream>
#include <string>
#include <fstream>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <cerrno>
#include <cstdlib>
#include <cctype>
#include <cstdio>
#include <csignal>
#include <set>
#include <map>
#include <sstream>
#include <chrono>
#include <algorithm>
#include <cmath>

// Ctrl+C never exits the REPL (law). Inside the editor, ISIG is off so 0x03
// arrives as a keystroke; anywhere else the kernel still raises SIGINT, so a
// handler must resume the loop instead of terminating.
static volatile sig_atomic_t g_sigint_seen = 0;
static void onSigint(int) { g_sigint_seen = 1; }

// units — small fixed conversion table for the `units` command. Factors are
// relative to one base unit per category; temperature is handled separately.
static bool convertUnit(double value, std::string from, std::string to, double& out, std::string& err) {
    for (char& ch : from) ch = (char)std::tolower((unsigned char)ch);
    for (char& ch : to) ch = (char)std::tolower((unsigned char)ch);
    if (from == to) { out = value; return true; }

    auto temp = [](const std::string& u, double v, bool toC) -> double {
        if (u == "c" || u == "celsius") return toC ? v : v;
        if (u == "f" || u == "fahrenheit") return toC ? (v - 32.0) * 5.0 / 9.0 : v * 9.0 / 5.0 + 32.0;
        return toC ? v - 273.15 : v + 273.15;
    };
    bool fromTemp = from == "c" || from == "celsius" || from == "f" || from == "fahrenheit" || from == "k" || from == "kelvin";
    bool toTemp = to == "c" || to == "celsius" || to == "f" || to == "fahrenheit" || to == "k" || to == "kelvin";
    if (fromTemp || toTemp) {
        if (!fromTemp || !toTemp) { err = "temperature units cannot mix with other categories"; return false; }
        double c = temp(from, value, true);
        if (c < -273.15) { err = "temperature is below absolute zero"; return false; }
        out = temp(to, c, false);
        return true;
    }

    struct Unit { const char* name; int cat; double factor; };
    static const Unit table[] = {
        {"m",0,1.0}, {"km",0,1000.0}, {"cm",0,0.01}, {"mm",0,0.001}, {"mi",0,1609.344},
        {"yd",0,0.9144}, {"ft",0,0.3048}, {"in",0,0.0254}, {"nmi",0,1852.0},
        {"kg",1,1.0}, {"g",1,0.001}, {"mg",1,0.000001}, {"lb",1,0.45359237},
        {"oz",1,0.028349523125}, {"st",1,6.35029318}, {"tonne",1,1000.0},
        {"m/s",2,1.0}, {"km/h",2,0.2777777777777778}, {"mph",2,0.44704}, {"kn",2,0.5144444444444445},
        {"l",3,1.0}, {"ml",3,0.001}, {"m3",3,1000.0}, {"gal",3,3.785411784},
        {"qt",3,0.946352946}, {"pt",3,0.473176473}, {"cup",3,0.2365882365}, {"floz",3,0.0295735295625},
        {"m2",4,1.0}, {"km2",4,1000000.0}, {"ha",4,10000.0}, {"acre",4,4046.8564224},
        {"ft2",4,0.09290304}, {"in2",4,0.00064516},
        {"b",5,1.0}, {"kb",5,1000.0}, {"mb",5,1000000.0}, {"gb",5,1000000000.0},
        {"tb",5,1000000000000.0}, {"kib",5,1024.0}, {"mib",5,1048576.0}, {"gib",5,1073741824.0},
        {"tib",5,1099511627776.0},
        {"s",6,1.0}, {"min",6,60.0}, {"h",6,3600.0}, {"day",6,86400.0}, {"week",6,604800.0},
        {"j",7,1.0}, {"kj",7,1000.0}, {"cal",7,4.184}, {"kcal",7,4184.0},
        {"wh",7,3600.0}, {"kwh",7,3600000.0},
        {"pa",8,1.0}, {"kpa",8,1000.0}, {"bar",8,100000.0}, {"atm",8,101325.0},
        {"psi",8,6894.757293168}, {"mmhg",8,133.322387415},
        {"rad",9,1.0}, {"deg",9,0.017453292519943295}, {"grad",9,0.015707963267948967},
    };
    const Unit* a = nullptr; const Unit* b = nullptr;
    for (const auto& u : table) {
        if (from == u.name) a = &u;
        if (to == u.name) b = &u;
    }
    if (!a || !b) { err = "unknown unit (try: m km mi kg lb lb c f k l gal m2 acre gb h cal psi rad deg)"; return false; }
    if (a->cat != b->cat) { err = "units belong to different categories"; return false; }
    out = value * a->factor / b->factor;
    return true;
}

static void printCaretError(const std::string& input, const CalcError& err) {
    std::cout << input << "\n";
    size_t col = err.col;
    if (col < 1) col = 1;
    if (col > input.size() + 1) col = input.size() + 1;
    // Parser columns count bytes; the echoed line renders UTF-8, so the caret
    // must count terminal cells (multibyte/wide chars shift it otherwise).
    std::cout << std::string(LineEditor::cellsBefore(input, col - 1), ' ') << "^\n";
    std::cout << err.msg << "\n";
}

// Paren balance of one physical line: > 0 means the expression is still open
// and the next REPL line continues it. The language has no string literals
// or comments, so every paren counts.
static int parenDelta(const std::string& s) {
    int d = 0;
    for (char c : s) { if (c == '(') d++; else if (c == ')') d--; }
    return d;
}

// writeFileAtomic — write to a sibling temp file (unique via mkstemp, never
// O_EXCL-less) then rename(2) over the destination. Never follows a
// pre-planted symlink at the destination, and never leaves a half-written
// config behind on a crash.
static bool writeFileAtomic(const std::string& path, const std::string& content) {
    std::string tmp = path + ".tmp.XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0) return false;
    const char* data = content.data();
    size_t left = content.size();
    while (left > 0) {
        ssize_t w = write(fd, data, left);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd); unlink(tmp.c_str());
            return false;
        }
        data += w; left -= (size_t)w;
    }
    if (close(fd) != 0) { unlink(tmp.c_str()); return false; }
    if (rename(tmp.c_str(), path.c_str()) != 0) { unlink(tmp.c_str()); return false; }
    return true;
}

static bool colorEnabled() {
    if (getenv("NO_COLOR")) return false;
    if (getenv("FORCE_COLOR")) return true; // --eval opt-in: color without a TTY
    const char* term = getenv("TERM");
    if (!term || std::string(term) == "dumb") return false;
    if (!isatty(STDOUT_FILENO)) return false;
    return true;
}

static std::string rgb(int r, int g, int b) {
    char buf[32];
    snprintf(buf, sizeof buf, "\033[38;2;%d;%d;%dm", r, g, b);
    return buf;
}

struct Theme {
    std::string name;
    int pr, pg, pb; // prompt
    int rr, rg, rb; // result
    int er, eg, eb; // error
    int hr, hg, hb; // hint
    int vr, vg, vb; // rule
    int ar, ag, ab; // accent
};

static const std::vector<Theme> ALL_THEMES = {
    // Original themes
    {"greenit", 123, 216, 143, 201, 228, 206, 192, 122, 110, 120, 153, 127, 18, 42, 31, 99, 201, 168},
    {"mono", 220, 220, 220, 240, 240, 240, 255, 80, 80, 130, 130, 130, 80, 80, 80, 220, 220, 220},
    {"ocean", 0, 180, 255, 240, 240, 240, 255, 100, 100, 150, 150, 150, 90, 90, 90, 0, 180, 255},
    {"ember", 255, 120, 40, 240, 240, 240, 255, 100, 80, 150, 150, 150, 90, 80, 70, 255, 120, 40},
    {"sakura", 255, 180, 220, 240, 240, 240, 255, 100, 140, 160, 140, 160, 100, 90, 100, 255, 180, 220},
    {"midnight", 150, 180, 255, 240, 240, 240, 255, 120, 150, 120, 120, 120, 60, 60, 80, 150, 180, 255},
    
    // Modern professional themes
    // Nord - Arctic Ice Studio (frost palette, low saturation, high readability)
    {"nord", 136, 192, 208, 216, 222, 233, 191, 97, 106, 76, 86, 106, 59, 66, 82, 136, 192, 208},
    
    // Catppuccin Mocha - Pastel colors, cozy aesthetic
    {"catppuccin", 203, 166, 247, 205, 214, 244, 243, 139, 168, 137, 180, 250, 30, 30, 46, 203, 166, 247},
    
    // Tokyo Night - Dark theme with vibrant accents
    {"tokyonight", 122, 162, 247, 192, 202, 245, 247, 118, 142, 187, 154, 247, 26, 27, 38, 122, 162, 247},
    
    // Dracula - Popular dark theme
    {"dracula", 189, 147, 249, 248, 248, 242, 255, 85, 85, 139, 233, 253, 40, 42, 54, 189, 147, 249},
    
    // Gruvbox Dark - Retro groove with warm colors
    {"gruvbox", 254, 128, 25, 235, 219, 178, 251, 73, 52, 131, 165, 152, 40, 40, 40, 254, 128, 25},
    
    // Solarized Dark - Scientific, colorblind-friendly
    {"solarized", 38, 139, 210, 131, 148, 150, 220, 50, 47, 42, 161, 152, 0, 43, 54, 38, 139, 210},
    
    // Cyberpunk - Neon aesthetic
    {"cyberpunk", 0, 255, 255, 220, 220, 220, 255, 0, 150, 150, 50, 200, 80, 80, 200, 0, 255, 255},
    
    // Matrix - Green on black, classic hacker look
    {"matrix", 0, 255, 43, 0, 255, 0, 0, 255, 0, 0, 179, 0, 0, 50, 50, 0, 255, 43},
    
    // Sunset - Warm orange/pink gradient
    {"sunset", 255, 154, 77, 255, 255, 255, 255, 100, 50, 255, 180, 100, 120, 80, 60, 255, 119, 197},
    
    // Aurora - Purple/blue/pink palette
    {"aurora", 180, 140, 255, 240, 240, 240, 255, 100, 200, 160, 140, 200, 90, 80, 120, 140, 100, 255},
    
    // Neon - Bright glowing colors
    {"neon", 0, 255, 255, 255, 255, 255, 255, 0, 150, 0, 255, 255, 100, 0, 255, 0, 255, 255},
    
    // Retro - CRT monitor aesthetic (amber on dark)
    {"retro", 255, 191, 0, 220, 220, 220, 255, 150, 0, 100, 80, 50, 50, 50, 50, 255, 215, 0},
    {"bluney", 125, 187, 255, 227, 239, 249, 240, 113, 120, 183, 205, 224, 14, 27, 46, 139, 213, 255},
    {"yellen", 242, 209, 78, 243, 232, 184, 199, 106, 82, 216, 169, 59, 36, 32, 12, 247, 222, 114},
};

static const Theme* findTheme(const std::string& name) {
    for (auto& t : ALL_THEMES) if (t.name == name) return &t;
    return nullptr;
}

static std::string configPath() {
    const char* home = getenv("HOME");
    std::string base = home ? home : std::string(".");
    return base + "/.config/plusalator/config";
}

// Return persisted theme name from config file, or "" if missing/invalid.
static std::string loadConfigTheme() {
    std::ifstream f(configPath());
    if (!f) return "";
    std::string line;
    while (std::getline(f, line)) {
        size_t a = line.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) continue;
        if (line[a] == '#' || line[a] == '/') continue; // comment
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        size_t ks = key.find_first_not_of(" \t");
        size_t ke = key.find_last_not_of(" \t");
        if (ks == std::string::npos) continue;
        key = key.substr(ks, ke - ks + 1);
        if (key != "theme") continue;
        std::string val = line.substr(eq + 1);
        size_t vs = val.find_first_not_of(" \t");
        size_t ve = val.find_last_not_of(" \t\r\n");
        if (vs == std::string::npos) return "";
        return val.substr(vs, ve - vs + 1);
    }
    return "";
}

// Persist theme name to config file (legacy single-key shim; the settings
// menu uses saveSettings below which also stores angle + radix).
static bool saveSettings(const std::string& themeName, const std::string& angle, const std::string& radixName);

static std::string esc(int r, int g, int b) {
    return colorEnabled() ? rgb(r, g, b) : "";
}
static std::string escReset() { return colorEnabled() ? "\033[0m" : ""; }
static std::string escBold() { return colorEnabled() ? "\033[1m" : ""; }
static std::string escDim() { return colorEnabled() ? "\033[2m" : ""; }
static std::string escItalic() { return colorEnabled() ? "\033[3m" : ""; }
static std::string rep(int n, const char* s) { std::string r; for (int i = 0; i < n; i++) r += s; return r; }

// Output radix for the result line: 10 (auto), 16, 8, 2, or 0 = scientific.
static int g_radix = 10;
static const char* radixName(int r) {
    return r == 16 ? "hex" : r == 8 ? "oct" : r == 2 ? "bin" : r == 0 ? "sci" : "dec";
}
static int radixFromName(const std::string& s) {
    return s == "hex" ? 16 : s == "oct" ? 8 : s == "bin" ? 2 : s == "sci" ? 0 : 10;
}
static bool parseIntArg(const std::string& s, double& out) {
    // strtod with full-consume check (trailing junk rejected, unlike >>).
    if (s.empty()) return false;
    char* end = nullptr;
    out = std::strtod(s.c_str(), &end);
    return end && *end == '\0' && std::isfinite(out);
}
static bool strictIntArg(const std::string& s, long long& out) {
    // Whole-token base-10 integer: "12abc" is rejected, unlike a bare
    // stol/stoll which would silently take the 12.
    size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return false;
    size_t b = s.find_last_not_of(" \t");
    std::string t = s.substr(a, b - a + 1);
    char* end = nullptr;
    errno = 0;
    long long v = std::strtoll(t.c_str(), &end, 10);
    if (errno != 0) return false; // out of long long range
    if (!end || *end != '\0') return false;
    out = v;
    return true;
}
static bool g_has_memory = false;
static double g_memory = 0.0;

// Persist user-defined variables to ~/.config/plusalator/vars. KEY=VALUE per
// line. Loaded on startup; saved on exit. Builtins (pi, ans, …) are skipped
// so they never shadow fresh constants.
static std::string varsPath() {
    const char* home = getenv("HOME");
    std::string base = home ? home : std::string(".");
    return base + "/.config/plusalator/vars";
}

static void saveUserVars(const Context& ctx) {
    const char* home = getenv("HOME");
    if (!home || !*home) return;
    // mkdir -p semantics: ensure each parent exists before creating the leaf
    std::string dir = std::string(home) + "/.config";
    mkdir(dir.c_str(), 0700);
    dir += "/plusalator";
    mkdir(dir.c_str(), 0700);
    std::string payload;
    if (g_has_memory) payload += "MEMORY=" + formatNumber(g_memory) + "\n";
    for (auto& kv : ctx.vars) {
        if (ctx.isBuiltin(kv.first)) continue;
        // MEMORY is the reserved memory-slot key; a user variable with the
        // same name would round-trip into g_memory and vanish, so keep it
        // out of the file entirely.
        if (kv.first.size() == 6) {
            std::string lower = kv.first;
            for (auto& c : lower) c = (char)tolower((unsigned char)c);
            if (lower == "memory") continue;
        }
        payload += kv.first + "=" + formatNumber(kv.second) + "\n";
    }
    writeFileAtomic(varsPath(), payload);
}

static void loadUserVars(Context& ctx) {
    std::ifstream f(varsPath());
    if (!f) return;
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        size_t ks = key.find_first_not_of(" \t\r\n");
        size_t ke = key.find_last_not_of(" \t\r\n");
        if (ks == std::string::npos || ke == std::string::npos) continue;
        key = key.substr(ks, ke - ks + 1);
        if (key.empty()) continue;
        if (key == "MEMORY" || key == "memory") {
            try { g_memory = std::stod(val); g_has_memory = true; } catch (...) {}
            continue;
        }
        if (ctx.isBuiltin(key)) continue;
        try { ctx.vars[key] = std::stod(val); } catch (...) {}
    }
}

// Persist all session settings (theme, angle, radix) so a restart continues
// where you left off. Unknown keys are ignored on load; the file stays the
// same simple KEY=VALUE format.
static bool saveSettings(const std::string& themeName, const std::string& angle, const std::string& radixName) {
    std::string path = configPath();
    // ensure every component (.config, plusalator dir) exists — same mkdir -p semantics
    for (size_t i = 1; i < path.size(); i++) {
        if (path[i] == '/') {
            mkdir(path.substr(0, i).c_str(), 0700);
        }
    }
    size_t slash = path.find_last_of('/');
    if (slash != std::string::npos) {
        std::string dir = path.substr(0, slash);
        mkdir(dir.c_str(), 0700);
    }
    std::string payload = "theme=" + themeName + "\n"
                        + "angle=" + angle + "\n"
                        + "mode=" + radixName + "\n";
    return writeFileAtomic(path, payload);
}

// Return one persisted setting (theme/angle/mode), or "" when unset.
static std::string loadSetting(const std::string& want) {
    std::ifstream f(configPath());
    if (!f) return "";
    std::string line;
    while (std::getline(f, line)) {
        size_t a = line.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) continue;
        if (line[a] == '#' || line[a] == '/') continue; // comment
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        size_t ks = key.find_first_not_of(" \t");
        size_t ke = key.find_last_not_of(" \t");
        if (ks == std::string::npos) continue;
        key = key.substr(ks, ke - ks + 1);
        if (key != want) continue;
        std::string val = line.substr(eq + 1);
        size_t vs = val.find_first_not_of(" \t");
        size_t ve = val.find_last_not_of(" \t\r\n");
        if (vs == std::string::npos) return "";
        return val.substr(vs, ve - vs + 1);
    }
    return "";
}

static std::string jsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

// Format a result honoring the active radix. Hex/oct/bin only apply to
// integral values; non-integers always print in decimal so no precision is lost.
static std::string formatValue(double v) {
    std::string base = formatNumber(v);
    bool integral = (v == std::floor(v)) && std::abs(v) < 9.2e18;
    if (!integral) return base;
    if (g_radix == 16) {
        char buf[64];
        unsigned long long u = (v < 0) ? (unsigned long long)(-v) : (unsigned long long)v;
        std::snprintf(buf, sizeof buf, "%llx", u);
        return std::string("0x") + (v < 0 ? "-" : "") + buf;
    }
    if (g_radix == 2) {
        if (v == 0) return "0b0";
        unsigned long long u = (unsigned long long)(v < 0 ? -v : v);
        std::string bits;
        while (u) { bits += (u & 1) ? "1" : "0"; u >>= 1; }
        std::string rev(bits.rbegin(), bits.rend());
        return std::string("0b") + (v < 0 ? "-" : "") + rev;
    }
    if (g_radix == 8) {
        if (v == 0) return "0o0";
        unsigned long long u = (unsigned long long)(v < 0 ? -v : v);
        std::string digits;
        while (u) { digits += char('0' + (u & 7)); u >>= 3; }
        std::string rev(digits.rbegin(), digits.rend());
        return std::string("0o") + (v < 0 ? "-" : "") + rev;
    }
    if (g_radix == 0) {
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.6e", v);
        return buf;
    }
    return base;
}

// Display width in columns: each UTF-8 sequence counts as one column. Adequate for
// the BMP glyphs used here (─ ⟨ ⟩ ➤ ·) and ASCII.
static size_t dispWidth(const std::string& s) {
    size_t n = 0;
    for (size_t i = 0; i < s.size(); ) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { i += 1; }
        else if ((c & 0xE0) == 0xC0) { i += 2; }
        else if ((c & 0xF0) == 0xE0) { i += 3; }
        else if ((c & 0xF8) == 0xF0) { i += 4; }
        else { i += 1; }
        n += 1;
    }
    return n;
}

static int termWidth() {
    struct winsize w;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_col > 0) return (int)w.ws_col;
    return 80;
}

struct Styled {
    std::string text;
    const Theme* theme;
    int r, g, b;
    bool bold = false;
    bool dim = false;
};

static void put(std::ostream& os, const Styled& s) {
    if (!colorEnabled()) { os << s.text; return; }
    if (s.bold) os << "\033[1m";
    if (s.dim) os << "\033[2m";
    os << "\033[38;2;" << s.r << ";" << s.g << ";" << s.b << "m";
    os << s.text;
    os << "\033[0m";
}

int main(int argc, char** argv) {
    struct sigaction sa{};
    sa.sa_handler = onSigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // no SA_RESTART: interrupt blocking reads so the loop resumes
    sigaction(SIGINT, &sa, nullptr);

    bool wantJson = false;
    for (int i = 1; i < argc; i++) {
        if (std::string(argv[i]) == "--json") {
            wantJson = true;
            for (int j = i; j < argc - 1; j++) argv[j] = argv[j + 1];
            --argc;
            --i;
        }
    }
    bool hasEval = false;
    for (int i = 1; i < argc; i++) {
        if (std::string(argv[i]) == "--eval") { hasEval = true; break; }
    }
    if (wantJson && !hasEval) {
        std::cerr << "--json requires --eval <expr>\n";
        return 2;
    }

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            std::cout << "Plusalator - a fancy interactive calculator REPL\n"
                      << "Usage: plusalator [--eval <expr>] [--json]\n";
            return 0;
        } else if (a == "--moo") {
            std::cout << " _______________________________\n"
                      << "< Calculator says moo. Math is herd. >\n"
                      << " -------------------------------\n"
                      << "        \\   ^__^\n"
                      << "         \\  (oo)\\_______\n"
                      << "            (__)\\       )\\/\\\n"
                      << "                ||----w |\n"
                      << "                ||     ||\n";
            return 0;
        } else if (a == "--version" || a == "-v") {
            std::cout << "plusalator 1.6.0\n";
            return 0;
        } else if (a == "--eval" && i + 1 < argc) {
            Context ctx;
            // --eval output stays machine-bare unless FORCE_COLOR=1 opts in;
            // then the number wears the active theme's result color.
            const Theme* evalTheme = &ALL_THEMES[0];
            {
                std::string saved = loadConfigTheme();
                if (!saved.empty()) {
                    const Theme* nt = findTheme(saved);
                    if (nt) evalTheme = nt;
                }
            }
            // Restore angle + radix so one-shot expressions match the session.
            {
                std::string angle = loadSetting("angle");
                if (angle == "deg") ctx.angle = Context::Angle::DEG;
                else if (angle == "grad") ctx.angle = Context::Angle::GRAD;
                g_radix = radixFromName(loadSetting("mode"));
            }
            const std::string expr = argv[++i];
            // Empty or separator-only input: nothing to evaluate, nothing to
            // print (no fabricated "0" result), still exit 0 per contract.
            if (!hasStatements(expr)) return 0;
            try {
                double result = evalLine(expr, ctx);
                if (wantJson) {
                    std::cout << "{\"expression\":\"" << jsonEscape(expr) << "\",\"result\":";
                    if (std::isfinite(result)) std::cout << formatNumber(result);
                    else std::cout << "null";
                    std::cout << "}\n";
                } else if (colorEnabled()) {
                    std::cout << esc(evalTheme->rr, evalTheme->rg, evalTheme->rb) << formatValue(result) << escReset() << "\n";
                } else {
                    std::cout << formatValue(result) << "\n";
                }
            } catch (const CalcError& err) {
                if (wantJson) {
                    std::cout << "{\"expression\":\"" << jsonEscape(expr) << "\",\"error\":\""
                              << jsonEscape(err.msg) << "\"}\n";
                } else {
                    printCaretError(expr, err);
                }
            } catch (const std::exception& err) {
                if (wantJson) {
                    std::cout << "{\"expression\":\"" << jsonEscape(expr) << "\",\"error\":\""
                              << jsonEscape(err.what()) << "\"}\n";
                } else {
                    printCaretError(expr, CalcError(err.what()));
                }
            }
            return 0;
        } else {
            std::cerr << "unknown argument: " << a << "\n";
            return 1;
        }
    }

    const Theme* cur = &ALL_THEMES[0];

    // Load persisted theme from config file (falls back to greenit default).
    {
        std::string saved = loadConfigTheme();
        if (!saved.empty()) {
            const Theme* nt = findTheme(saved);
            if (nt) cur = nt;
        }
    }

    Context ctx;
    loadUserVars(ctx);   // user vars from last session

    // Restore angle unit + output radix.
    std::string angleName = "rad";
    {
        std::string angle = loadSetting("angle");
        if (angle == "deg") { ctx.angle = Context::Angle::DEG; angleName = "deg"; }
        else if (angle == "grad") { ctx.angle = Context::Angle::GRAD; angleName = "grad"; }
        g_radix = radixFromName(loadSetting("mode"));
    }

    LineEditor edit;

    bool errorFlash = false;

    auto promptText = [&cur, &errorFlash]() -> std::string {
        std::string out;
        // ⟨  accent brackets
        out += escBold() + esc(cur->ar, cur->ag, cur->ab) + "⟨" + escReset();
        out += " ";
        // plusa  hint color, italic
        out += escItalic() + esc(cur->hr, cur->hg, cur->hb) + "plusa" + escReset();
        out += " ";
        // ⟩  accent bracket
        out += esc(cur->ar, cur->ag, cur->ab) + "⟩" + escReset();
        out += " ";
        // ➤  accent, bold — flashes rose once on error
        int ar = cur->ar, ag = cur->ag, ab = cur->ab;
        if (errorFlash) { ar = 255; ag = 100; ab = 140; errorFlash = false; }
        out += escBold() + esc(ar, ag, ab) + "➤" + escReset() + " ";
        return out;
    };

    auto transientPromptText = [&cur]() -> std::string {
        std::string out;
        out += escDim();
        out += esc(cur->ar, cur->ag, cur->ab) + "⟨" + escReset();
        out += " ";
        out += esc(cur->hr, cur->hg, cur->hb) + "plusa" + escReset();
        out += " ";
        out += esc(cur->ar, cur->ag, cur->ab) + "⟩" + escReset();
        out += " ";
        out += escBold() + esc(cur->ar, cur->ag, cur->ab) + "➤" + escReset();
        out += escReset() + " ";
        return out;
    };

    auto printLine1 = [&cur, &ctx, &angleName]() {
        // Clear the current line (in case the cursor is mid-prompt from a prior
        // edit), then draw the gradient rule + right-side dim status on its own
        // line, and advance so the prompt lands on the next line.
        std::cout << "\r\033[2K";
        int w = termWidth();
        std::string status = cur->name + " · " + std::to_string((int)ctx.vars.size()) + " vars " + std::to_string((int)ctx.funcs.size()) + " funcs";
        if (angleName != "rad") status += " · " + angleName;
        if (g_radix != 10) status += std::string(" · ") + radixName(g_radix);
        if (g_has_memory) status += " · M";
        size_t slen = dispWidth(status);
        int ruleCells = w - (int)slen - 2;
        if (ruleCells < 0) ruleCells = 0;
        if ((int)slen > w - 2) {
            // Too wide: truncate on a UTF-8 sequence boundary. resize() counts
            // bytes while dispWidth() counts cells, and the status contains
            // 2-byte '·' — a plain resize would cut mid-glyph (and even clip
            // the last character when the status merely fits).
            int maxCells = w - 2;
            size_t seen = 0, bytes = 0;
            while (bytes < status.size() && (int)seen < maxCells) {
                unsigned char c0 = (unsigned char)status[bytes];
                size_t seq = c0 < 0x80 ? 1 : (c0 & 0xE0) == 0xC0 ? 2 : (c0 & 0xF0) == 0xE0 ? 3 : (c0 & 0xF8) == 0xF0 ? 4 : 1;
                if (bytes + seq > status.size()) seq = status.size() - bytes;
                seen++; bytes += seq;
            }
            status.resize(bytes);
        }
        for (int i = 0; i < ruleCells; i++) {
            double f = (ruleCells > 1) ? (1.0 - std::abs(2.0 * i / (double)(ruleCells - 1) - 1.0)) : 1.0;
            int r = (int)(cur->hr * (1.0 - f) + cur->ar * f);
            int g = (int)(cur->hg * (1.0 - f) + cur->ag * f);
            int b = (int)(cur->hb * (1.0 - f) + cur->ab * f);
            std::cout << esc(r, g, b) << "─";
        }
        std::cout << escReset() << "  " << escDim() << status << escReset() << "\n";
    };

    auto printBanner = [&cur]() {
        std::string text = bannerText();
        // split into rows, trim trailing empty rows
        std::vector<std::string> rows;
        size_t start = 0;
        while (true) {
            size_t nl = text.find('\n', start);
            std::string row = (nl == std::string::npos) ? text.substr(start) : text.substr(start, nl - start);
            rows.push_back(row);
            if (nl == std::string::npos) break;
            start = nl + 1;
        }
        while (!rows.empty() && rows.back().empty()) rows.pop_back();
        // Also remove empty rows from the beginning
        while (!rows.empty() && rows.front().empty()) rows.erase(rows.begin());
        int n = (int)rows.size();
        for (int i = 0; i < n; i++) {
            if (rows[i].empty()) { std::cout << "\n"; continue; }
            // Enhanced multi-gradient: accent -> prompt -> result -> accent
            double f = (n > 1) ? (double)i / (double)(n - 1) : 0.0;
            int r, g, b;
            if (f < 0.33) {
                // Top third: accent to prompt
                double t = f * 3.0;
                r = (int)(cur->ar * (1 - t) + cur->pr * t);
                g = (int)(cur->ag * (1 - t) + cur->pg * t);
                b = (int)(cur->ab * (1 - t) + cur->pb * t);
            } else if (f < 0.66) {
                // Middle third: prompt to result
                double t = (f - 0.33) * 3.0;
                r = (int)(cur->pr * (1 - t) + cur->rr * t);
                g = (int)(cur->pg * (1 - t) + cur->rg * t);
                b = (int)(cur->pb * (1 - t) + cur->rb * t);
            } else {
                // Bottom third: result to accent
                double t = (f - 0.66) * 3.0;
                // Clamp t to [0, 1] to avoid negative interpolation
                if (t < 0.0) t = 0.0;
                if (t > 1.0) t = 1.0;
                r = (int)(cur->rr * (1 - t) + cur->ar * t);
                g = (int)(cur->rg * (1 - t) + cur->ag * t);
                b = (int)(cur->rb * (1 - t) + cur->ab * t);
            }
            std::cout << escBold() << esc(r, g, b) << rows[i] << escReset() << "\n";
        }
    };

    printBanner();
    std::cout << esc(cur->hr, cur->hg, cur->hb) << "Tip: type " << escReset() << escBold()
              << esc(cur->pr, cur->pg, cur->pb) << "help" << escReset()
              << esc(cur->hr, cur->hg, cur->hb) << " for commands, or enter an expression to calculate."
              << escReset() << "\n";

    while (true) {
        printLine1();
        edit.setTransientPrompt(transientPromptText());
        std::string line;
        if (!edit.edit(line, promptText())) break; // Ctrl+D on empty -> quit
        if (line.empty()) { continue; }
        if (line == "quit" || line == "exit" || line == "q") break;
        if (line == "sandwich") {
            std::cout << esc(cur->pr, cur->pg, cur->pb) << "Okay." << escReset() << "\n";
            continue;
        }

        // Multi-line continuation: an unbalanced '(' keeps the expression
        // open; further lines join it with single spaces (the tokenizer
        // treats newlines as whitespace anyway, so joining preserves the AST
        // and keeps error carets column-accurate). An empty continuation
        // line cancels the whole entry; Ctrl+D on an empty buffer quits.
        bool cancelled = false, quitNow = false;
        while (parenDelta(line) > 0) {
            std::string cont;
            if (!edit.edit(cont, escDim() + "... " + escReset())) { quitNow = true; break; }
            size_t ca = cont.find_first_not_of(" \t");
            size_t cb = cont.find_last_not_of(" \t");
            if (ca == std::string::npos) { cancelled = true; break; }
            line += " ";
            line += cont.substr(ca, cb - ca + 1);
        }
        if (quitNow) break;
        if (cancelled) {
            std::cout << escDim() << "(cancelled)" << escReset() << "\n";
            continue;
        }
        // Lines without a single statement (";" or whitespace-only) are silent
        // no-ops — they must not fabricate a "= 0" result.
        if (!hasStatements(line)) continue;

        std::cout << "\r\033[K" << escDim() << "⟨ ·· ⟩ ➤ " << line << escReset() << "\n";

        // tokenize first word for command dispatch
        size_t a0 = line.find_first_not_of(" \t");
        size_t b0 = line.find_last_not_of(" \t");
        std::string trimmed = (a0 == std::string::npos) ? "" : line.substr(a0, b0 - a0 + 1);
        size_t sp = trimmed.find_first_of(" \t"); // commands separate on space or tab
        std::string cmd = (sp == std::string::npos) ? trimmed : trimmed.substr(0, sp);
        std::string arg = (sp == std::string::npos) ? "" : trimmed.substr(sp + 1);
        // trim arg
        size_t a1 = arg.find_first_not_of(" \t");
        if (a1 != std::string::npos) arg = arg.substr(a1);

        // No-argument commands must not swallow the rest of the line:
        // `ans * 2` is an expression, not the `ans` command with junk after it.
        // Commands that legitimately take arguments (ms/m+/m-/mode/del/settings)
        // are deliberately absent from this set. quit/exit/q too — their extra
        // words are ignored on purpose.
        static const std::set<std::string> noArgCmds = {
            "ans", "vars", "funcs", "builtins", "history", "clear", "theme",
            "constants", "reset", "config", "version", "about",
            "mr", "mc", "deg", "rad", "grad",
        };
        if (!arg.empty() && noArgCmds.count(cmd)) cmd = "\x01expr"; // sentinel: evaluate as expression

        if (cmd == "help") {
            const int W = 72, LC = 22, RC = 44;
            std::cout << esc( cur->vr, cur->vg, cur->vb) << "┌" << rep(W - 2, "─") << "┐" << escReset() << "\n";
            std::cout << esc( cur->vr, cur->vg, cur->vb) << "│" << escDim()
                      << std::string(2, ' ') << "Plusalator" << escReset()
                      << std::string(W - 2 - 2 - 10, ' ')
                      << esc( cur->vr, cur->vg, cur->vb) << "│" << escReset() << "\n";
            std::cout << esc( cur->vr, cur->vg, cur->vb) << "├" << rep(LC + 2, "─") << "┬" << rep(RC + 1, "─") << "┤" << escReset() << "\n";
            struct HelpRow { std::string c, d; };
            HelpRow rows[] = {
                {"<expr>", "evaluate; '(' continues next line"},
                {"help", "show this help box"},
                {"vars", "list variables and values"},
                {"funcs", "list user functions with signatures"},
                {"builtins", "list every built-in function"},
                {"history", "show command history"},
                {"export vars|history [path]", "write variables or history to CSV"},
                {"plot <f(x)>[,<g(x)>] [xmin xmax]", "ASCII plot, comma to overlay curves"},
                {"table <f(x)> [xmin xmax [step]]", "evaluate f(x) over a range"},
                {"stats <n...>", "count/min/max/sum/mean/median/stddev"},
                {"units <v> <from> <to>", "convert length, mass, speed, volume, area, data, time, energy, pressure, angle, temperature"},
                {"bench <expr> [n]", "time n evaluations (default 100000)"},
                {"clear", "clear screen and re-banner"},
                {"theme", "list available themes"},
                {"settings", "interactive settings menu (switch theme)"},
                {"primes [n]", "list primes up to n (max 1000)"},
                {"factorize / factors", "prime factorization of n"},
                {"isprime", "1 if n is prime, else 0"},
                {"nextprime/prevprime", "next/previous prime strictly after/before n"},
                {"cbrt", "cube root of x"},
                {"asinh/acosh/atanh", "inverse hyperbolic sine/cosine/tangent"},
                {"sinh/cosh/tanh", "hyperbolic sine/cosine/tangent"},
                {"atan2/trunc/mean", "2-arg arctan / truncate / mean"},
                {"gcd/lcm", "n-ary greatest common / least common multiple"},
                {"gamma", "gamma function (extends x!)"},
                {"log(x,base)", "any-base logarithm"},
                {"normpdf/normcdf", "normal distribution density / CDF"},
                {"binomcdf/poissoncdf", "cumulative binomial / Poisson distributions"},
                {"det2/det3", "2x2 / 3x3 determinants; modpow modular exponentiation"},
                {"ncr/npr", "combinations / permutations of n things r at a time"},
                {"clamp", "constrain x to [lo, hi]"},
                {"sign/fact", "sign of x (signum) / x! factorial"},
                {"log2", "base-2 logarithm"},
                {"ms <expr>", "store expression into memory"},
                {"mr", "recall memory"},
                {"m+ <expr>", "add expression to memory"},
                {"m- <expr>", "subtract expression from memory"},
                {"mc", "clear memory"},
                {"deg / rad / grad", "set angle unit for trig"},
                {"mode <dec|hex|bin|oct|sci>", "set output radix"},
                {"constants", "list built-in constants"},
                {"reset", "clear user vars & functions"},
                {"del <name>", "delete a variable or function"},
                {"config", "show config path and active theme"},
                {"version / about", "show version and build info"},
                {"quit / exit / q", "exit the REPL"},
            };
            for (auto& row : rows) {
                std::cout << esc( cur->vr, cur->vg, cur->vb) << "│ " << escBold()
                          << esc( cur->pr, cur->pg, cur->pb) << row.c;
                size_t lcPad = row.c.size() < (size_t)LC ? (size_t)LC - row.c.size() : 0;
                std::cout << std::string(lcPad, ' ') << escReset();
                std::string disp = row.d.size() > (size_t)RC ? row.d.substr(0, RC - 1) + "~" : row.d;
                std::cout << esc( cur->vr, cur->vg, cur->vb) << " │ " << disp;
                size_t rcPad = disp.size() < (size_t)RC ? (size_t)RC - disp.size() : 0;
                std::cout << std::string(rcPad, ' ')
                          << esc( cur->vr, cur->vg, cur->vb) << "│" << escReset() << "\n";
            }
            std::cout << esc( cur->vr, cur->vg, cur->vb) << "└" << rep(W - 2, "─") << "┘" << escReset() << "\n";
        } else if (cmd == "vars") {
            std::set<std::pair<std::string,std::string>> rows;
            for (auto& kv : ctx.vars) rows.insert({kv.first, formatNumber(kv.second)});
            for (auto& kv : rows) {
                std::cout << esc( cur->pr, cur->pg, cur->pb) << kv.first << escReset()
                          << " = " << esc( cur->rr, cur->rg, cur->rb) << kv.second << escReset() << "\n";
            }
        } else if (cmd == "funcs") {
            if (ctx.funcs.empty()) {
                std::cout << escDim() << "(no user functions)" << escReset() << "\n";
            }
            std::vector<std::reference_wrapper<const std::pair<const std::string, UserFunc>>> funcs;
            funcs.reserve(ctx.funcs.size());
            for (auto& kv : ctx.funcs) funcs.emplace_back(kv);
            std::sort(funcs.begin(), funcs.end(), [](auto& a, auto& b){ return a.get().first < b.get().first; });
            for (auto& fk : funcs) {
                auto& kv = fk.get();
                std::cout << esc( cur->pr, cur->pg, cur->pb) << kv.first << escReset() << "(";
                for (size_t j = 0; j < kv.second.params.size(); j++) {
                    if (j) std::cout << ", ";
                    std::cout << escDim() << kv.second.params[j] << escReset();
                }
                std::cout << ")\n";
            }
        } else if (cmd == "builtins") {
            // Every built-in function, wrapped to the terminal width.
            auto table = builtinFunctionTable();
            std::vector<std::string> names;
            names.reserve(table.size());
            for (auto& kv : table)
                names.push_back(kv.first + (kv.second < 0 ? "/1+" : "/" + std::to_string(kv.second)));
            std::cout << escDim() << names.size() << " built-in functions" << escReset()
                      << escDim() << "  (name/argc, name/1+ = variadic)" << escReset() << "\n";
            int w = termWidth();
            if (w < 24) w = 24;
            int used = 0;
            for (auto& n : names) {
                int nw = (int)dispWidth(n) + 2;
                if (used > 0 && used + nw > w) { std::cout << "\n"; used = 0; }
                std::cout << esc( cur->pr, cur->pg, cur->pb) << n << escReset() << " ";
                used += nw;
            }
            std::cout << "\n";
        } else if (cmd == "history") {
            const auto& h = edit.history();
            if (h.empty()) {
                std::cout << escDim() << "(no history)" << escReset() << "\n";
            }
            for (size_t i = 0; i < h.size(); i++) {
                std::cout << escDim() << (i + 1) << escReset() << "  " << h[i] << "\n";
            }
        } else if (cmd == "export") {
            std::istringstream es(arg);
            std::string kind, path;
            es >> kind >> path;
            auto csvQuote = [](const std::string& s) {
                std::string out = "\"";
                for (char ch : s) { if (ch == '"') out += "\"\""; else out += ch; }
                out += '"';
                return out;
            };
            if (kind != "vars" && kind != "history") {
                std::cout << escDim() << "usage: export vars|history [path]" << escReset() << "\n";
            } else {
                if (path.empty()) {
                    std::string cfg = configPath();
                    size_t slash = cfg.find_last_of('/');
                    path = (slash == std::string::npos ? std::string(".") : cfg.substr(0, slash)) + "/" + kind + ".csv";
                }
                std::ofstream out(path);
                if (!out) {
                    std::cout << esc( cur->er, cur->eg, cur->eb) << "cannot write " << path << escReset() << "\n";
                } else {
                    if (kind == "vars") {
                        std::vector<std::pair<std::string, double>> rows(ctx.vars.begin(), ctx.vars.end());
                        std::sort(rows.begin(), rows.end(), [](auto& a, auto& b){ return a.first < b.first; });
                        out << "name,value\n";
                        for (auto& kv : rows) out << csvQuote(kv.first) << "," << csvQuote(formatNumber(kv.second)) << "\n";
                    } else {
                        out << "index,expression\n";
                        const auto& h = edit.history();
                        for (size_t i = 0; i < h.size(); i++) out << (i + 1) << "," << csvQuote(h[i]) << "\n";
                    }
                    out.close();
                    std::cout << esc( cur->pr, cur->pg, cur->pb) << "exported " << kind << escReset()
                              << escDim() << " → " << path << escReset() << "\n";
                }
            }
        } else if (cmd == "units") {
            std::istringstream us(arg);
            double value = 0; std::string from, to, extra;
            double result = 0; std::string err;
            if (!(us >> value >> from >> to) || (us >> extra)) {
                std::cout << escDim() << "usage: units <value> <from> <to>   e.g. units 5 km mi" << escReset() << "\n";
            } else if (!convertUnit(value, from, to, result, err)) {
                std::cout << esc( cur->er, cur->eg, cur->eb) << err << escReset() << "\n";
            } else {
                std::cout << esc( cur->pr, cur->pg, cur->pb) << formatNumber(value) << " " << from
                          << escReset() << " = " << esc( cur->rr, cur->rg, cur->rb)
                          << formatNumber(result) << " " << to << escReset() << "\n";
            }
        } else if (cmd == "bench") {
            std::vector<std::string> tokens;
            {
                std::istringstream ts(arg);
                std::string tok;
                while (ts >> tok) tokens.push_back(tok);
            }
            long n = 100000;
            size_t exprCount = tokens.size();
            if (!tokens.empty()) {
                // Strict: the trailing token must be a whole integer ("12abc"
                // is not), otherwise it stays part of the expression.
                long long v;
                if (strictIntArg(tokens.back(), v)) { n = (long)v; exprCount = tokens.size() - 1; }
            }
            std::string expr;
            for (size_t i = 0; i < exprCount; i++) { if (i) expr += ' '; expr += tokens[i]; }
            if (n < 1) n = 1;
            if (n > 10000000) n = 10000000;
            if (expr.empty()) {
                std::cout << escDim() << "usage: bench <expr> [n]   (default 100000 evaluations)" << escReset() << "\n";
            } else {
                volatile double sink = 0;
                bool failed = false;
                auto start = std::chrono::steady_clock::now();
                for (long i = 0; i < n; i++) {
                    try { sink += evalLine(expr, ctx); }
                    catch (const CalcError& err) {
                        std::cout << esc( cur->er, cur->eg, cur->eb) << err.msg << escReset() << "\n";
                        failed = true;
                        break;
                    }
                }
                auto stop = std::chrono::steady_clock::now();
                if (!failed) {
                    double us = std::chrono::duration<double, std::micro>(stop - start).count();
                    std::cout << esc( cur->pr, cur->pg, cur->pb) << "bench" << escReset()
                              << " " << expr << escDim() << "  ·  " << n << " evals  ·  "
                              << escReset() << esc( cur->rr, cur->rg, cur->rb)
                              << formatNumber(us / (double)n) << " µs/eval" << escReset()
                              << escDim() << "  ·  total " << formatNumber(us / 1000.0) << " ms"
                              << escReset() << "\n";
                }
            }
        } else if (cmd == "plot") {
            // plot <f(x)>[,<g(x)>] [xmin xmax] — the last two tokens are the
            // range when both parse as numbers; commas overlay up to 3 curves.
            std::vector<std::string> tokens;
            {
                std::istringstream ts(arg);
                std::string tok;
                while (ts >> tok) tokens.push_back(tok);
            }
            double xmin = -10.0, xmax = 10.0;
            size_t exprCount = tokens.size();
            if (tokens.size() >= 3) {
                double a = 0, b = 0;
                // parseIntArg rejects trailing junk ("12abc" is not a range
                // bound), unlike a bare stod which would silently take the 12.
                if (parseIntArg(tokens[tokens.size() - 2], a)
                    && parseIntArg(tokens[tokens.size() - 1], b)) {
                    xmin = a; xmax = b;
                    exprCount -= 2;
                }
            }
            std::string expr;
            for (size_t i = 0; i < exprCount; i++) { if (i) expr += ' '; expr += tokens[i]; }

            if (expr.empty()) {
                std::cout << escDim() << "usage: plot <f(x)>[,<g(x)>] [xmin xmax]   e.g. plot sin(x),cos(x) -6.28 6.28" << escReset() << "\n";
            } else if (!(xmax > xmin)) {
                std::cout << esc( cur->er, cur->eg, cur->eb) << "range needs xmax > xmin" << escReset() << "\n";
            } else {
                std::vector<std::string> funcs;
                {
                    size_t start = 0;
                    while (start <= expr.size()) {
                        size_t comma = expr.find(',', start);
                        std::string part = expr.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                        size_t f = part.find_first_not_of(" \t");
                        size_t l = part.find_last_not_of(" \t");
                        if (f != std::string::npos) funcs.push_back(part.substr(f, l - f + 1));
                        if (comma == std::string::npos) break;
                        start = comma + 1;
                    }
                }
                if (funcs.empty()) funcs.push_back(expr);
                if (funcs.size() > 3) funcs.resize(3);

                bool hadX = ctx.vars.find("x") != ctx.vars.end();
                double oldX = hadX ? ctx.vars.at("x") : 0.0;

                const int W = 57, H = 17;
                std::vector<std::vector<double>> ys(funcs.size(), std::vector<double>(W, 0.0));
                std::vector<std::vector<bool>> okv(funcs.size(), std::vector<bool>(W, false));
                double ymin = 0, ymax = 0;
                bool any = false;
                for (size_t fi = 0; fi < funcs.size(); fi++) {
                    for (int i = 0; i < W; i++) {
                        double x = xmin + (xmax - xmin) * i / (double)(W - 1);
                        ctx.vars["x"] = x;
                        try {
                            double y = evalLine(funcs[fi], ctx);
                            if (std::isfinite(y)) {
                                ys[fi][i] = y;
                                okv[fi][i] = true;
                                if (!any) { ymin = ymax = y; any = true; }
                                else { ymin = std::min(ymin, y); ymax = std::max(ymax, y); }
                            }
                        } catch (const CalcError&) {}
                    }
                }
                if (hadX) ctx.vars["x"] = oldX; else ctx.vars.erase("x");

                if (!any) {
                    std::cout << esc( cur->er, cur->eg, cur->eb) << "no real values for '" << expr
                              << "' in [" << formatNumber(xmin) << ", " << formatNumber(xmax) << "]" << escReset() << "\n";
                } else {
                    double span = ymax - ymin;
                    if (span < 1e-12) span = 1.0;
                    ymin -= span * 0.08;
                    ymax += span * 0.08;
                    auto rowOf = [&](double y) {
                        long r = std::lround((ymax - y) / (ymax - ymin) * (H - 1));
                        return (int)std::max<long>(0, std::min<long>(H - 1, r));
                    };
                    std::vector<std::string> g(H, std::string(W, ' '));
                    int row0 = (ymin <= 0 && 0 <= ymax) ? rowOf(0) : -1;
                    int col0 = (xmin <= 0 && 0 <= xmax)
                                   ? (int)std::lround((0 - xmin) / (xmax - xmin) * (W - 1)) : -1;
                    if (row0 >= 0) for (int c = 0; c < W; c++) g[row0][c] = (c == col0) ? '+' : '-';
                    if (col0 >= 0) for (int r = 0; r < H; r++) if (g[r][col0] == ' ') g[r][col0] = '|';

                    static const char marks[3] = {'#', '+', '*'};
                    for (size_t fi = 0; fi < funcs.size(); fi++) {
                        int prev = -1;
                        for (int c = 0; c < W; c++) {
                            if (!okv[fi][c]) { prev = -1; continue; }
                            int r = rowOf(ys[fi][c]);
                            if (prev >= 0) {
                                int lo = std::min(prev, r), hi = std::max(prev, r);
                                for (int rr = lo; rr <= hi; rr++) g[rr][c] = marks[fi];
                            }
                            g[r][c] = marks[fi];
                            prev = r;
                        }
                    }
                    std::cout << "\n";
                    for (int r = 0; r < H; r++) {
                        for (char ch : g[r]) {
                            if (ch == '#') std::cout << esc( cur->ar, cur->ag, cur->ab) << "█" << escReset();
                            else if (ch == '+') std::cout << esc( cur->rr, cur->rg, cur->rb) << "▚" << escReset();
                            else if (ch == '*') std::cout << esc( cur->hr, cur->hg, cur->hb) << "▓" << escReset();
                            else if (ch == ' ') std::cout << ' ';
                            else std::cout << escDim() << ch << escReset();
                        }
                        std::cout << "\n";
                    }
                    std::cout << escDim() << "x " << formatNumber(xmin) << " … " << formatNumber(xmax)
                              << "   y " << formatNumber(ymin) << " … " << formatNumber(ymax) << escReset() << "\n";
                    for (size_t fi = 0; fi < funcs.size(); fi++) {
                        int rr2 = fi == 0 ? cur->ar : fi == 1 ? cur->rr : cur->hr;
                        int gg2 = fi == 0 ? cur->ag : fi == 1 ? cur->rg : cur->hg;
                        int bb2 = fi == 0 ? cur->ab : fi == 1 ? cur->rb : cur->hb;
                        std::cout << "  " << esc(rr2, gg2, bb2) << marks[fi] << "  " << funcs[fi] << escReset() << "\n";
                    }
                }
            }
        } else if (cmd == "table") {
            // table <f(x)> [xmin xmax [step]] — sample f(x) at a fixed step.
            std::vector<std::string> tokens;
            {
                std::istringstream ts(arg);
                std::string tok;
                while (ts >> tok) tokens.push_back(tok);
            }
            double xmin = -5.0, xmax = 5.0, step = 0.0;
            size_t exprCount = tokens.size();
            if (tokens.size() >= 4) {
                double a = 0, b = 0, c = 0;
                if (parseIntArg(tokens[tokens.size() - 3], a)
                    && parseIntArg(tokens[tokens.size() - 2], b)
                    && parseIntArg(tokens[tokens.size() - 1], c) && c > 0) {
                    xmin = a; xmax = b; step = c; exprCount -= 3;
                }
            }
            if (exprCount == tokens.size() && tokens.size() >= 3) {
                double a = 0, b = 0;
                if (parseIntArg(tokens[tokens.size() - 2], a) && parseIntArg(tokens[tokens.size() - 1], b)) {
                    xmin = a; xmax = b; exprCount -= 2;
                }
            }
            std::string expr;
            for (size_t i = 0; i < exprCount; i++) { if (i) expr += ' '; expr += tokens[i]; }

            if (expr.empty()) {
                std::cout << escDim() << "usage: table <f(x)> [xmin xmax [step]]   e.g. table x^2 0 4 1" << escReset() << "\n";
            } else if (!(xmax > xmin)) {
                std::cout << esc( cur->er, cur->eg, cur->eb) << "range needs xmax > xmin" << escReset() << "\n";
            } else {
                if (step <= 0) step = (xmax - xmin) / 10.0;
                double rawRows = std::floor((xmax - xmin) / step + 1e-9) + 1.0;
                long rows = 100;
                if (std::isfinite(rawRows) && rawRows < 100.0) rows = rawRows < 1.0 ? 1 : (long)rawRows;
                bool hadX = ctx.vars.find("x") != ctx.vars.end();
                double oldX = hadX ? ctx.vars.at("x") : 0.0;
                std::cout << escDim() << std::setw(16) << "x" << std::setw(18) << "f(x)" << escReset() << "\n";
                for (long r = 0; r < rows; r++) {
                    double x = xmin + step * (double)r;
                    if (x > xmax + 1e-9) break;
                    ctx.vars["x"] = x;
                    std::string value;
                    try { value = formatNumber(evalLine(expr, ctx)); }
                    catch (const CalcError& err) { value = std::string("error: ") + err.msg; }
                    std::cout << esc( cur->pr, cur->pg, cur->pb) << std::setw(16)
                              << formatNumber(x) << escReset()
                              << esc( cur->rr, cur->rg, cur->rb) << std::setw(18)
                              << value << escReset() << "\n";
                }
                if (hadX) ctx.vars["x"] = oldX; else ctx.vars.erase("x");
            }
        } else if (cmd == "ans") {
            std::cout << esc( cur->pr, cur->pg, cur->pb) << "ans" << escReset()
                      << " = " << esc( cur->rr, cur->rg, cur->rb)
                      << formatNumber(ctx.vars.at("ans")) << escReset() << "\n";
        } else if (cmd == "ms") {
            if (arg.empty()) { std::cout << esc( cur->er, cur->eg, cur->eb) << "usage: ms <expr>" << escReset() << "\n"; }
            else {
                try {
                    g_memory = evalLine(arg, ctx); g_has_memory = true;
                    std::cout << esc( cur->pr, cur->pg, cur->pb) << "memory" << escReset()
                              << " = " << esc( cur->rr, cur->rg, cur->rb) << formatValue(g_memory) << escReset() << "\n";
                } catch (const CalcError& err) {
                    std::cout << esc( cur->er, cur->eg, cur->eb) << err.msg << escReset() << "\n";
                }
            }
        } else if (cmd == "mr") {
            if (!g_has_memory) { std::cout << escDim() << "memory is empty (ms <expr> to store)" << escReset() << "\n"; }
            else {
                // Recall feeds `ans` so the value can chain in the next expression.
                ctx.vars["ans"] = g_memory;
                std::cout << esc( cur->pr, cur->pg, cur->pb) << "memory" << escReset()
                          << " = " << esc( cur->rr, cur->rg, cur->rb) << formatValue(g_memory) << escReset() << "\n";
            }
        } else if (cmd == "m+" || cmd == "m-") {
            if (arg.empty()) { std::cout << esc( cur->er, cur->eg, cur->eb) << "usage: " << cmd << " <expr>" << escReset() << "\n"; }
            else {
                try {
                    double v = evalLine(arg, ctx);
                    g_memory += (cmd == "m+") ? v : -v;
                    g_has_memory = true;
                    std::cout << esc( cur->pr, cur->pg, cur->pb) << "memory" << escReset()
                              << " = " << esc( cur->rr, cur->rg, cur->rb) << formatValue(g_memory) << escReset() << "\n";
                } catch (const CalcError& err) {
                    std::cout << esc( cur->er, cur->eg, cur->eb) << err.msg << escReset() << "\n";
                }
            }
        } else if (cmd == "mc") {
            g_memory = 0.0; g_has_memory = false;
            std::cout << escDim() << "memory cleared" << escReset() << "\n";
        } else if (cmd == "deg" || cmd == "rad" || cmd == "grad") {
            if (cmd == "deg") { ctx.angle = Context::Angle::DEG; angleName = "deg"; }
            else if (cmd == "grad") { ctx.angle = Context::Angle::GRAD; angleName = "grad"; }
            else { ctx.angle = Context::Angle::RAD; angleName = "rad"; }
            saveSettings(cur->name, angleName, radixName(g_radix));
            std::cout << escDim() << "angle unit: " << angleName << " (trig + inverse trig follow it)" << escReset() << "\n";
        } else if (cmd == "mode") {
            if (arg == "hex") g_radix = 16;
            else if (arg == "oct") g_radix = 8;
            else if (arg == "bin") g_radix = 2;
            else if (arg == "sci") g_radix = 0;
            else if (arg == "dec" || arg.empty()) g_radix = 10;
            else {
                std::cout << esc( cur->er, cur->eg, cur->eb) << "unknown mode: " << arg << " (dec|hex|oct|bin|sci)" << escReset() << "\n";
                continue; // stay in the REPL loop
            }
            const char* name = radixName(g_radix);
            saveSettings(cur->name, angleName, name);
            std::cout << escDim() << "output mode: " << name << (g_radix == 10 ? " (automatic)" : "") << escReset() << "\n";
        } else if (cmd == "constants") {
            struct ConstGroup { const char* title; std::vector<std::pair<std::string, double>> items; };
            static const std::vector<ConstGroup> groups = {
                {"Geometry", {{"pi", 3.14159265358979323846}, {"tau", 6.28318530717958647692}, {"phi", 1.61803398874989484820}}},
                {"Mechanics", {{"grav", 9.80665}, {"G", 6.67430e-11}}},
                {"Thermodynamics", {{"kB", 1.380649e-23}, {"R", 8.314462618}, {"NA", 6.02214076e23}, {"c", 2.99792458e8}, {"qe", 1.602176634e-19}, {"h", 6.62607015e-34}, {"hbar", 1.054571817e-34}, {"sigma", 5.670374419e-8}}},
                {"Electromagnetism", {{"eps0", 8.8541878128e-12}, {"mu0", 1.25663706212e-6}}},
                {"Atoms & masses", {{"u", 1.66053906660e-27}, {"m_e", 9.1093837015e-31}, {"m_p", 1.67262192369e-27}, {"e", 2.71828182845904523536}}},
            };
            for (auto& g : groups) {
                std::cout << escDim() << "─ " << g.title << " ─" << escReset() << "\n";
                for (auto& c : g.items) {
                    std::cout << esc( cur->pr, cur->pg, cur->pb) << "  " << c.first << escReset()
                              << " = " << esc( cur->rr, cur->rg, cur->rb)
                              << formatNumber(c.second) << escReset() << "\n";
                }
            }
        } else if (cmd == "stats" || cmd == "stat") {
            std::string a = arg;
            for (auto& ch : a) if (ch == ',') ch = ' ';
            std::istringstream ss(a);
            std::vector<double> v;
            std::string tok;
            bool badTok = false;
            while (ss >> tok) {
                double x;
                // Strict per token: istream >> would silently drop the junk in
                // "3x" (or take "12" of "12abc") and compute on partial data.
                if (!parseIntArg(tok, x)) { badTok = true; break; }
                v.push_back(x);
            }
            if (badTok) {
                std::cout << esc( cur->er, cur->eg, cur->eb) << "stats: not a number: " << tok << escReset() << "\n";
                continue;
            }
            if (v.empty()) {
                std::cout << escDim() << "usage: stats <n1> <n2> ...   (or comma-separated)" << escReset() << "\n";
                continue;
            }
            std::sort(v.begin(), v.end());
            double sum = 0;
            for (double q : v) sum += q;
            double mean = sum / v.size();
            double med = (v.size() % 2) ? v[v.size() / 2]
                                        : (v[v.size() / 2 - 1] + v[v.size() / 2]) / 2;
            double var = 0;
            for (double q : v) var += (q - mean) * (q - mean);
            var /= v.size();
            std::cout << esc( cur->pr, cur->pg, cur->pb) << "stats" << escReset()
                      << escDim() << "  ·  n=" << v.size() << escReset() << "\n";
            auto row = [&](const char* name, double value) {
                std::cout << escDim() << "  " << std::left << std::setw(8) << name << escReset()
                          << esc( cur->rr, cur->rg, cur->rb) << formatNumber(value) << escReset() << "\n";
            };
            row("min", v.front());
            row("max", v.back());
            row("sum", sum);
            row("mean", mean);
            row("median", med);
            row("stddev", std::sqrt(var));
        } else if (cmd == "primes" || cmd == "factorize" || cmd == "factors") {
            long long n = 0;
            if (arg.empty()) {
                n = 100;
            } else if (!strictIntArg(arg, n)) { // strict: "12abc" is not an integer
                std::cout << esc( cur->er, cur->eg, cur->eb) << "invalid integer: " << arg << escReset() << "\n";
                continue;
            }
            if (n < 2) {
                std::cout << esc( cur->er, cur->eg, cur->eb) << "needs an integer >= 2" << escReset() << "\n";
            } else if (cmd == "primes") {
                // list all primes up to n; cap display to avoid a 10k wall of text
                long long capped = std::min<long long>(n, 1000);
                std::vector<long long> pr;
                for (long long k = 2; k <= capped; k++) {
                    bool p = true;
                    for (long long d = 2; d * d <= k; d++) {
                        if (k % d == 0) { p = false; break; }
                    }
                    if (p) pr.push_back(k);
                }
                int col = 0;
                for (auto q : pr) { std::cout << esc( cur->rr, cur->rg, cur->rb) << q << escReset() << "  "; if (++col % 10 == 0) std::cout << "\n"; }
                if (!pr.empty() && col % 10 != 0) std::cout << "\n";
                std::cout << escDim() << "\n" << pr.size() << " primes <= " << capped << (capped < n ? "  (capped at 1000)" : "") << escReset() << "\n";
            } else if (cmd == "factorize" || cmd == "factors") {
                long long m = n;
                std::cout << esc( cur->pr, cur->pg, cur->pb) << n << escReset() << " = ";
                std::vector<long long> factors;
                long long d = 2;
                while (d * d <= m) {
                    while (m % d == 0) { factors.push_back(d); m /= d; }
                    d += (d == 2 ? 1 : 2);
                }
                if (m > 1) factors.push_back(m);
                if (factors.empty()) { std::cout << escDim() << "(prime)" << escReset() << "\n"; }
                else {
                    for (size_t i = 0; i < factors.size(); i++) {
                        if (i) std::cout << escDim() << " x " << escReset();
                        std::cout << esc( cur->rr, cur->rg, cur->rb) << factors[i] << escReset();
                    }
                    std::cout << "\n";
                }
            }
        } else if (cmd == "reset") {
            for (auto it = ctx.vars.begin(); it != ctx.vars.end(); ) {
                if (ctx.isBuiltin(it->first)) { it->second = (it->first == "ans") ? 0.0 : it->second; ++it; }
                else it = ctx.vars.erase(it);
            }
            ctx.funcs.clear();
            std::cout << escDim() << "state reset" << escReset() << "\n";
        } else if (cmd == "del") {
            if (arg.empty()) {
                std::cout << esc( cur->er, cur->eg, cur->eb) << "usage: del <name>" << escReset() << "\n";
            } else {
                bool protected_ = ctx.isBuiltin(arg);
                if (protected_) {
                    std::cout << esc( cur->er, cur->eg, cur->eb) << "cannot delete built-in: " << arg << escReset() << "\n";
                } else if (ctx.vars.erase(arg)) {
                    std::cout << escDim() << "deleted variable: " << arg << escReset() << "\n";
                } else if (ctx.funcs.erase(arg)) {
                    std::cout << escDim() << "deleted function: " << arg << escReset() << "\n";
                } else {
                    std::cout << esc( cur->er, cur->eg, cur->eb) << "no such variable or function: " << arg << escReset() << "\n";
                }
            }
        } else if (cmd == "config") {
            std::cout << escDim() << "config: " << configPath() << escReset() << "\n";
            std::cout << esc( cur->pr, cur->pg, cur->pb) << "theme" << escReset()
                      << " = " << esc( cur->rr, cur->rg, cur->rb) << cur->name << escReset() << "\n";
        } else if (cmd == "version" || cmd == "about") {
            std::cout << escBold() << esc( cur->pr, cur->pg, cur->pb) << "plusalator 1.6.0" << escReset() << "\n";
            std::cout << escDim() << "Fancy interactive C++17 calculator REPL — stdlib only, Qalculate-flavored engine." << escReset() << "\n";
            std::cout << escDim() << "Theme: " << cur->name << " · config: " << configPath() << escReset() << "\n";
        } else if (cmd == "clear") {
            std::cout << "\033[2J\033[3J\033[H";
            printBanner();
        } else if (cmd == "theme") {
            for (auto& t : ALL_THEMES) {
                bool isCur = (&t == cur);
                std::cout << (isCur ? "* " : "  ");
                put(std::cout, {t.name, &t, t.pr, t.pg, t.pb, true});
                std::cout << "  " << esc(t.ar, t.ag, t.ab) << "████" << escReset();
                if (isCur) std::cout << "  ← current";
                std::cout << "\n";
            }
            std::cout << escDim() << "current: " << cur->name << " — use 'settings' to switch theme" << escReset() << "\n";
        } else if (cmd == "settings") {
            while (true) {
                printLine1();
                std::cout << escBold() << esc(cur->pr, cur->pg, cur->pb) << "⚙ settings" << escReset() << "\n\n";
                std::cout << escDim() << "  1 · theme    current: " << cur->name << escReset() << "\n";
                std::cout << escDim() << "  2 · config   " << configPath() << escReset() << "\n";
                std::cout << escDim() << "  3 · back" << escReset() << "\n";
                std::string choice;
                if (!edit.edit(choice, promptText())) break;
                size_t c0 = choice.find_first_not_of(" \t");
                size_t c1 = choice.find_last_not_of(" \t");
                if (c0 == std::string::npos) continue;
                choice = choice.substr(c0, c1 - c0 + 1);
                if (choice == "back" || choice == "3" || choice == "q" || choice == "quit") break;
                if (choice == "theme" || choice == "1") {
                    while (true) {
                        printLine1();
                        std::cout << escBold() << esc(cur->pr, cur->pg, cur->pb) << "⚙ settings › theme" << escReset() << "\n\n";
                        int idx = 0;
                        for (auto& t : ALL_THEMES) {
                            std::cout << escDim() << "  " << (++idx) << escReset() << " ";
                            put(std::cout, {t.name, &t, t.pr, t.pg, t.pb, true});
                            std::cout << escReset() << "  " << esc(t.ar, t.ag, t.ab) << "████" << escReset() << " " << t.name;
                            if (&t == cur) std::cout << escDim() << "  ← current" << escReset();
                            std::cout << "\n";
                        }
                        std::cout << escDim() << "  0 · back" << escReset() << "\n";
                        std::string pick;
                        if (!edit.edit(pick, promptText())) break;
                        size_t p0 = pick.find_first_not_of(" \t");
                        size_t p1 = pick.find_last_not_of(" \t");
                        if (p0 == std::string::npos) continue;
                        pick = pick.substr(p0, p1 - p0 + 1);
                        if (pick == "back" || pick == "0" || pick == "q") break;
                        const Theme* nt = nullptr;
                        try { int n = std::stoi(pick); if (n >= 1 && n <= (int)ALL_THEMES.size()) nt = &ALL_THEMES[n - 1]; } catch (...) {}
                        if (!nt) nt = findTheme(pick);
                        if (nt) { cur = nt; saveSettings(nt->name, angleName, radixName(g_radix)); break; }
                        std::cout << "\n" << esc(cur->er, cur->eg, cur->eb) << "unknown theme: " << pick << escReset() << "\n";
                    }
                } else if (choice == "config" || choice == "2") {
                    printLine1();
                    std::cout << escDim() << "config: " << configPath() << escReset() << "\n";
                    std::cout << esc(cur->pr, cur->pg, cur->pb) << "theme" << escReset()
                              << " = " << esc(cur->rr, cur->rg, cur->rb) << cur->name << escReset() << "\n";
                    std::string wait;
                    if (!edit.edit(wait, promptText())) break;
                } else {
                    // Allow direct theme selection by number in settings menu
                    const Theme* nt = nullptr;
                    try { int n = std::stoi(choice); if (n >= 1 && n <= (int)ALL_THEMES.size()) nt = &ALL_THEMES[n - 1]; } catch (...) {}
                    if (nt) { cur = nt; saveSettings(nt->name, angleName, radixName(g_radix)); }
                    else {
                        std::cout << "\n" << esc(cur->er, cur->eg, cur->eb) << "unknown setting: " << choice << escReset() << "\n";
                    }
                }
            }
        } else if (cmd == "quit" || cmd == "exit" || cmd == "q") {
            break;
        } else {
            try {
                double result = evalLine(line, ctx);
                std::cout << esc( cur->rr, cur->rg, cur->rb) << "= " << formatValue(result) << escReset() << "\n";
            } catch (const CalcError& err) {
                errorFlash = true;
                std::cout << line << "\n";
                size_t col = err.col;
                if (col < 1) col = 1;
                if (col > line.size() + 1) col = line.size() + 1;
                // Bytes -> rendered cells so the caret lands under wide chars.
                std::cout << std::string(LineEditor::cellsBefore(line, col - 1), ' ') << "^\n";
                std::cout << esc( cur->er, cur->eg, cur->eb) << err.msg << escReset() << "\n";
            } catch (const std::exception& err) {
                std::cout << esc( cur->er, cur->eg, cur->eb) << err.what() << escReset() << "\n";
            }
        }
        if (g_sigint_seen) { // external SIGINT outside the editor: resume, never exit
            g_sigint_seen = 0;
            std::cout << "\n";
        }
    }
    saveUserVars(ctx);   // persist user-defined variables to ~/.config/plusalator/vars
    std::cout << "\n";
    return 0;
}
