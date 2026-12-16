#include "calc.h"
#include <cctype>
#include <cstdlib>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <limits>
#include <algorithm>
#include <sstream>

static bool isIdentStart(char c) { return std::isalpha((unsigned char)c) || c == '_'; }
static bool isIdentChar(char c) { return std::isalnum((unsigned char)c) || c == '_'; }

// Maximum recursion depth for the expression parser, guarding against
// stack exhaustion on pathologically nested input.
static constexpr int kMaxParseDepth = 256;

// Maximum tokens per statement. Unary-'-' chains and '=' chains recurse the
// parser once per token, and left-deep BinOp/'!' chains recurse eval once per
// token, so a huge pasted line would otherwise exhaust the stack (SIGSEGV).
// The cap turns those inputs into a clean "expression too long" error; it is
// far beyond any sane expression. Kept equal to kMaxEvalDepth below.
static constexpr size_t kMaxTokens = 4096;

// Maximum live eval-descent depth. Every guarded eval node (BinOp/UnaryOp/
// PostfixOp/Call) consumes at least one token, so a single statement can
// never descend deeper than kMaxTokens — the cap only ever fires for nested
// user-function recursion (callDepth cap 64 x deep bodies), which callDepth
// alone does not bound. Equal to kMaxTokens with a strict > comparison: lone
// statements never false-positive, and even sanitizer-inflated frames (measured
// >1 KB each under ASAN) fit the 8 MB stack with >3 MB margin.
static constexpr int kMaxEvalDepth = 4096;

// RAII guard counting eval descent; throws a clean CalcError at the cap.
// On the throw path the counter is decremented before throwing so the
// destructor (not running for a failed construction) cannot double-decrement.
struct EvalDepthGuard {
    Context& ctx;
    explicit EvalDepthGuard(Context& c) : ctx(c) {
        if (++ctx.evalDepth > kMaxEvalDepth) { ctx.evalDepth--; throw CalcError("expression nested too deeply", 0); }
    }
    ~EvalDepthGuard() { ctx.evalDepth--; }
};

static bool startsValue(TokenType t) {
    return t == TokenType::Number || t == TokenType::Ident || t == TokenType::LParen;
}

// ---------- tokenizer ----------

Parser::Parser(std::string input) : input_(std::move(input)) {}

void Parser::tokenize() {
    tokens_.clear();
    size_t i = 0, n = input_.size();
    size_t col = 1;
    while (i < n) {
        char c = input_[i];
        if (c == ' ' || c == '\t') { col++; i++; continue; }
        if (c == '\n' || c == '\r') { col = 1; i++; continue; }
        // Cap checked only where a token would be produced, so trailing
        // whitespace after a maximal statement stays legal.
        if (tokens_.size() >= kMaxTokens) throw CalcError("expression too long", col);

        size_t tokCol = col;

        if (std::isdigit((unsigned char)c) || (c == '.' && i + 1 < n && std::isdigit((unsigned char)input_[i + 1]))) {
            std::string lex;
            bool isHex = false, isBin = false, isOct = false;
            if (c == '0' && i + 1 < n) {
                char n2 = input_[i + 1];
                if (n2 == 'x' || n2 == 'X') { isHex = true; lex = "0x"; i += 2; col += 2; }
                else if (n2 == 'b' || n2 == 'B') { isBin = true; lex = "0b"; i += 2; col += 2; }
                else if (n2 == 'o' || n2 == 'O') { isOct = true; lex = "0o"; i += 2; col += 2; }
            }
            if (isHex || isBin || isOct) {
                while (i < n) {
                    char d = input_[i];
                    bool ok;
                    if (isHex) ok = std::isxdigit((unsigned char)d);
                    else if (isBin) ok = (d == '0' || d == '1');
                    else ok = (d >= '0' && d <= '7');
                    if (!ok) break;
                    lex += d; i++; col++;
                }
                // strip the base prefix before converting
                std::string digits = lex.substr(2);
                if (digits.empty()) // "0x"/"0b"/"0o" alone are malformed, not zero
                    throw CalcError(std::string("expected ") +
                                    (isHex ? "hex" : isBin ? "binary" : "octal") +
                                    " digits after '" + lex + "'", tokCol);
                int base = isHex ? 16 : (isBin ? 2 : 8);
                double v = 0;
                for (char d : digits) {
                    int digit = -1;
                    if (d >= '0' && d <= '9') digit = d - '0';
                    else if (d >= 'a' && d <= 'f') digit = d - 'a' + 10;
                    else if (d >= 'A' && d <= 'F') digit = d - 'A' + 10;
                    if (digit < 0 || digit >= base) break;
                    v = v * base + digit;
                }
                tokens_.push_back({TokenType::Number, lex, tokCol, v});
            } else {
                std::string lex;
                bool hasDot = false;
                if (c == '.') { lex = "."; i++; col++; hasDot = true; }
                while (i < n) {
                    char d = input_[i];
                    if (std::isdigit((unsigned char)d)) { lex += d; i++; col++; }
                    else if (d == '.' && !hasDot) { lex += d; i++; col++; hasDot = true; }
                    else break;
                }
                if (i < n && (input_[i] == 'e' || input_[i] == 'E')) {
                    char expsign = 0;
                    size_t j = i + 1;
                    if (j < n && (input_[j] == '+' || input_[j] == '-')) expsign = input_[j], j++;
                    if (j < n && std::isdigit((unsigned char)input_[j])) {
                        lex += input_[i]; i++; col++;
                        if (expsign) { lex += expsign; i++; col++; }
                        while (i < n && std::isdigit((unsigned char)input_[i])) { lex += input_[i]; i++; col++; }
                    }
                }
                char* end = nullptr;
                errno = 0;
                double v = std::strtod(lex.c_str(), &end);
                if (errno == ERANGE) v = std::numeric_limits<double>::infinity();
                tokens_.push_back({TokenType::Number, lex, tokCol, v});
            }
            continue;
        }

        if (isIdentStart(c)) {
            std::string lex;
            while (i < n && isIdentChar(input_[i])) { lex += input_[i]; i++; col++; }
            tokens_.push_back({TokenType::Ident, lex, tokCol, 0.0});
            continue;
        }

        switch (c) {
            case '+': tokens_.push_back({TokenType::Plus, "+", tokCol, 0.0}); break;
            case '-': tokens_.push_back({TokenType::Minus, "-", tokCol, 0.0}); break;
            case '*': tokens_.push_back({TokenType::Star, "*", tokCol, 0.0}); break;
            case '/': tokens_.push_back({TokenType::Slash, "/", tokCol, 0.0}); break;
            case '^': tokens_.push_back({TokenType::Caret, "^", tokCol, 0.0}); break;
            case '(': tokens_.push_back({TokenType::LParen, "(", tokCol, 0.0}); break;
            case ')': tokens_.push_back({TokenType::RParen, ")", tokCol, 0.0}); break;
            case ',': tokens_.push_back({TokenType::Comma, ",", tokCol, 0.0}); break;
            case ';': tokens_.push_back({TokenType::Semicolon, ";", tokCol, 0.0}); break;
            case '%': tokens_.push_back({TokenType::Percent, "%", tokCol, 0.0}); break;
            case '!': tokens_.push_back({TokenType::Fact, "!", tokCol, 0.0}); break;
            case '=': tokens_.push_back({TokenType::Assign, "=", tokCol, 0.0}); break;
            default: throw CalcError("unexpected character", tokCol);
        }
        i++; col++;
    }
    tokens_.push_back({TokenType::Eof, "", col, 0.0});
    pos_ = 0;
}

Token Parser::peek() const { return tokens_[pos_]; }
Token Parser::next() { return tokens_[pos_++]; }
bool Parser::is(TokenType t) const { return tokens_[pos_].type == t; }

// ---------- parser ----------

std::unique_ptr<Expr> Parser::parse() {
    tokenize();
    auto expr = parseExpr();
    if (!is(TokenType::Eof)) {
        Token t = peek();
        throw CalcError("unexpected trailing input", t.col);
    }
    return expr;
}

std::unique_ptr<Expr> Parser::parseExpr() {
    if (depth_ >= kMaxParseDepth) throw CalcError("expression nested too deeply", peek().col);
    depth_++;
    struct DepthGuard { int& d; ~DepthGuard() { d--; } } guard{depth_};
    return parseAssign();
}

std::unique_ptr<Expr> Parser::parseAssign() {
    auto left = parseAdd();
    if (is(TokenType::Assign)) {
        next(); // consume '='
        auto right = parseAssign();
        if (dynamic_cast<Var*>(left.get())) {
            return std::make_unique<BinOp>('=', std::move(left), std::move(right));
        }
        if (auto* call = dynamic_cast<Call*>(left.get())) {
            bool allParams = true;
            for (auto& a : call->args()) {
                if (!dynamic_cast<Var*>(a.get())) { allParams = false; break; }
            }
            if (allParams && !call->args().empty()) {
                return std::make_unique<BinOp>('=', std::move(left), std::move(right));
            }
            throw CalcError("invalid assignment target", 0);
        }
        throw CalcError("invalid assignment target", 0);
    }
    return left;
}

std::unique_ptr<Expr> Parser::parseAdd() {
    auto left = parseMul();
    while (is(TokenType::Plus) || is(TokenType::Minus)) {
        char op = next().text[0];
        auto right = parseMul();
        left = std::make_unique<BinOp>(op, std::move(left), std::move(right));
    }
    return left;
}

std::unique_ptr<Expr> Parser::parseMul() {
    auto left = parseUnary();
    while (true) {
        if (is(TokenType::Star) || is(TokenType::Slash)) {
            char op = next().text[0];
            auto right = parseUnary();
            left = std::make_unique<BinOp>(op, std::move(left), std::move(right));
            continue;
        }
        if (startsValue(peek().type)) {
            const Expr* base = left.get();
            if (const auto* un = dynamic_cast<const UnaryOp*>(base)) {
                if (un->op() == '-') base = un->operand();
            }
            if (dynamic_cast<const Num*>(base) && peek().type == TokenType::Number) {
                throw CalcError("implicit multiplication between two numbers is not allowed", peek().col);
            }
            auto right = parseUnary();
            left = std::make_unique<BinOp>('*', std::move(left), std::move(right));
            continue;
        }
        break;
    }
    return left;
}

std::unique_ptr<Expr> Parser::parseUnary() {
    if (is(TokenType::Minus)) {
        next();
        auto operand = parseUnary();
        return std::make_unique<UnaryOp>('-', std::move(operand));
    }
    return parsePower();
}

std::unique_ptr<Expr> Parser::parsePower() {
    auto base = parsePostfix();
    if (is(TokenType::Caret)) {
        next();
        auto exp = parseUnary(); // right associative
        return std::make_unique<BinOp>('^', std::move(base), std::move(exp));
    }
    return base;
}

std::unique_ptr<Expr> Parser::parsePostfix() {
    auto node = parsePrimary();
    while (is(TokenType::Fact) || is(TokenType::Percent)) {
        char kind = next().text[0];
        node = std::make_unique<PostfixOp>(kind, std::move(node));
    }
    return node;
}

std::unique_ptr<Expr> Parser::parsePrimary() {
    if (is(TokenType::Number)) {
        Token t = next();
        return std::make_unique<Num>(t.number);
    }
    if (is(TokenType::Ident)) {
        Token t = next();
        if (is(TokenType::LParen)) {
            next();
            std::vector<std::unique_ptr<Expr>> args;
            if (!is(TokenType::RParen)) {
                while (true) {
                    args.push_back(parseExpr());
                    if (is(TokenType::Comma)) { next(); continue; }
                    break;
                }
            }
            if (!is(TokenType::RParen)) throw CalcError("expected ')'", peek().col);
            next();
            return std::make_unique<Call>(t.text, std::move(args), t.col);
        }
        return std::make_unique<Var>(t.text, t.col);
    }
    if (is(TokenType::LParen)) {
        next();
        auto node = parseExpr();
        if (!is(TokenType::RParen)) throw CalcError("expected ')'", peek().col);
        next();
        return node;
    }
    throw CalcError("expected expression", peek().col);
}

// ---------- context ----------

Context::Context() : builtins{"pi", "tau", "e", "phi", "ans", "c", "grav", "h", "hbar", "eps0", "mu0", "G", "NA", "kB", "R", "qe", "u", "m_e", "m_p", "sigma"} {
    vars["pi"] = 3.14159265358979323846;
    vars["tau"] = 6.28318530717958647692;
    vars["e"] = 2.71828182845904523536;
    vars["phi"] = 1.61803398874989484820;
    vars["ans"] = 0.0;
    // scientific constants
    vars["c"] = 2.99792458e8;          // speed of light (m/s)
    vars["grav"] = 9.80665;            // standard gravity (m/s^2)
    vars["h"] = 6.62607015e-34;        // Planck constant (J·s)
    vars["hbar"] = 1.054571817e-34;    // reduced Planck constant (J·s)
    vars["e"] = 2.71828182845904523536; // Euler's number — already set above; kept for clarity
    vars["eps0"] = 8.8541878128e-12;   // vacuum permittivity (F/m)
    vars["mu0"] = 1.25663706212e-6;    // vacuum permeability (N/A^2)
    vars["G"] = 6.67430e-11;           // gravitational constant (m^3/kg/s^2)
    vars["NA"] = 6.02214076e23;        // Avogadro constant (mol^-1)
    vars["kB"] = 1.380649e-23;         // Boltzmann constant (J/K)
    vars["R"] = 8.314462618;           // molar gas constant (J/mol/K)
    vars["qe"] = 1.602176634e-19;      // elementary charge (C)
    vars["u"] = 1.66053906660e-27;     // atomic mass unit (kg)
    vars["m_e"] = 9.1093837015e-31;    // electron mass (kg)
    vars["m_p"] = 1.67262192369e-27;   // proton mass (kg)
    vars["sigma"] = 5.670374419e-8;    // Stefan-Boltzmann constant (W/m^2/K^4)
    vars["phi"] = 1.61803398874989484820; // golden ratio — already set above
}

bool Context::isBuiltin(const std::string& name) const {
    return builtins.count(name) != 0;
}

static std::string suggestName(const std::string& name, const Context& ctx);

double Context::lookup(const std::string& name, size_t col) const {
    for (auto it = locals.rbegin(); it != locals.rend(); ++it) {
        auto f = it->find(name);
        if (f != it->end()) return f->second;
    }
    auto f = vars.find(name);
    if (f != vars.end()) return f->second;
    throw CalcError(suggestName(name, *this), col);
}

void Context::setVar(const std::string& name, double value) {
    if (!locals.empty()) locals.back()[name] = value;
    else vars[name] = value;
}

void Context::pushFrame() { locals.emplace_back(); }
void Context::popFrame() { locals.pop_back(); }

// ---------- expression evaluation ----------

static double factorial(double v) {
    if (v < 0 || v != std::floor(v) || v > 170)
        throw CalcError("factorial argument must be a non-negative integer <= 170", 0);
    double r = 1;
    for (int i = 2; i <= (int)v; i++) r *= i;
    return r;
}

static long long wholeArg(double value, size_t maximum) {
    if (!std::isfinite(value) || value < 0 || value != std::floor(value) || (unsigned long long)value > maximum) {
        throw CalcError("expected a non-negative whole number in range", 0);
    }
    return (long long)value;
}

static long long divcountHelper(double value) {
    long long n = wholeArg(value, 1000000000000ULL);
    if (n == 0) return 0;
    long long count = 0;
    for (long long d = 1; d <= n / d; ++d) {
        if (n % d == 0) count += (d * d == n) ? 1 : 2;
    }
    return count;
}

static double totientHelper(double value) {
    long long n = wholeArg(value, 1000000000ULL);
    if (n <= 1) return n == 1 ? 1.0 : 0.0;
    long long result = n;
    long long factor = 2;
    long long rest = n;
    while (factor <= rest / factor) {
        if (rest % factor == 0) {
            result -= result / factor;
            while (rest % factor == 0) rest /= factor;
        }
        factor += (factor == 2) ? 1 : 2;
    }
    if (rest > 1) result -= result / rest;
    return (double)result;
}

static double modpowHelper(double base, double exponent, double modulus) {
    if (!std::isfinite(base) || std::abs(base) > 9007199254740992.0) throw CalcError("modpow base is out of range", 0);
    if (base != std::floor(base)) throw CalcError("modpow base must be an integer", 0); // no silent truncation
    long long b = (long long)base;
    long long e = wholeArg(exponent, 1000000000000ULL);
    long long m = wholeArg(modulus, 9007199254740992ULL);
    if (m == 0) throw CalcError("modpow modulus cannot be zero", 0);
    unsigned __int128 bmod = (unsigned __int128)(((b % m) + m) % m);
    unsigned __int128 mmod = (unsigned __int128)(unsigned long long)m;
    unsigned __int128 mul = 1;
    long long remaining = e;
    while (remaining > 0) {
        if ((remaining & 1) != 0) mul = (mul * bmod) % mmod;
        remaining >>= 1;
        if (remaining) bmod = (bmod * bmod) % mmod;
    }
    return (double)(unsigned long long)mul;
}

static double poissonSumHelper(double kValue, double lambda) {
    long long k = wholeArg(kValue, 1000000ULL);
    if (!std::isfinite(lambda) || lambda < 0.0) throw CalcError("poissoncdf requires a finite non-negative lambda", 0);
    if (lambda <= 100.0) {
        // forward recurrence: exp(-lambda) is still representable, and each term shrinks
        double term = std::exp(-lambda);
        double sum = term;
        for (long long i = 1; i <= k; ++i) {
            term *= lambda / (double)i;
            sum += term;
        }
        return sum;
    }
    // backward recurrence from the (well-conditioned) k-th term
    double term = std::exp(-lambda + k * std::log(lambda) - std::lgamma(k + 1.0));
    double sum = term;
    for (long long i = k - 1; i >= 0; --i) {
        term = term * (i + 1) / lambda;
        sum += term;
    }
    return sum;
}

static const std::map<std::string, int> builtinArgCount = {
    {"sqrt",1},{"sin",1},{"cos",1},{"tan",1},{"asin",1},{"acos",1},{"atan",1},
    {"cot",1},{"csc",1},{"sec",1},
    {"ln",1},{"log2",1},{"exp",1},{"abs",1},{"floor",1},{"ceil",1},{"round",1},{"trunc",1},
    {"pow",2},{"mod",2},{"hypot",2},{"cbrt",1},{"asinh",1},{"acosh",1},{"atanh",1},{"isprime",1},{"nextprime",1},{"prevprime",1},
    {"clamp",3},{"sign",1},{"ncr",2},{"npr",2},{"fact",1},{"gamma",1},
    // 2026 overhaul siblings (Pythonator mirrors): sinh/cosh/tanh, atan2, trunc
    {"sinh",1},{"cosh",1},{"tanh",1},{"atan2",2},
    {"normpdf",3},{"normcdf",3},{"binompdf",3},{"binomcdf",3},{"poissonpdf",2},{"poissoncdf",2},
    {"logistic",1},{"erf",1},{"det2",4},{"det3",9},{"divcount",1},{"totient",1},
    {"modpow",3},{"floordiv",2},{"ceildiv",2}
};

// Functions evaluated outside builtinArgCount because they take a variable
// number of arguments (or, for log, one *or two*): handled in Call::eval.
// They must never be shadowable by a user definition either.
static const std::set<std::string> specialFuns = {"min", "max", "mean", "gcd", "lcm", "log"};

// trial-division primality test: shared by isprime/nextprime/prevprime
static bool isprime_helper(long long n) {
    if (n < 2) return false;
    if (n == 2) return true;
    if ((n & 1) == 0) return false;
    for (long long d = 3; d <= n / d; d += 2) if (n % d == 0) return false;
    return true;
}

// "Did you mean" for unknown names: bounded levenshtein over
// vars+funcs+builtins, so typos point at the fix instead of a dead end.
// Bounds: names under 3 chars match almost everything (noise), and the
// levenshtein table is O(len(a)*len(b)) per candidate — an unbounded
// identifier (paste can be megabytes) would hang the error path, so long
// names get no suggestion at all. Short names (<=4 chars) only suggest
// distance-1 hits; longer ones allow distance <=2.
static int levDist(const std::string& a, const std::string& b) {
    std::vector<int> prev(b.size() + 1), cur(b.size() + 1);
    for (size_t j = 0; j <= b.size(); j++) prev[j] = (int)j;
    for (size_t i = 1; i <= a.size(); i++) {
        cur[0] = (int)i;
        for (size_t j = 1; j <= b.size(); j++) {
            int cost = a[i - 1] == b[j - 1] ? 0 : 1;
            int m = prev[j] + 1;
            if (cur[j - 1] + 1 < m) m = cur[j - 1] + 1;
            if (prev[j - 1] + cost < m) m = prev[j - 1] + cost;
            cur[j] = m;
        }
        prev.swap(cur);
    }
    return prev[b.size()];
}

static std::string suggestName(const std::string& name, const Context& ctx) {
    if (name.size() < 3 || name.size() > 32) return "unknown name: " + name;
    std::vector<std::string> cand;
    for (auto& kv : ctx.vars) cand.push_back(kv.first);
    for (auto& kv : ctx.funcs) cand.push_back(kv.first);
    for (auto& kv : builtinArgCount) cand.push_back(kv.first);
    for (auto& s : specialFuns) cand.push_back(s);
    std::sort(cand.begin(), cand.end());
    cand.erase(std::unique(cand.begin(), cand.end()), cand.end());
    std::string best; int bestD = (name.size() <= 4) ? 2 : 3; // exclusive bound: short names only distance 1
    for (auto& c : cand) {
        // levenshtein is at least the length gap; skip candidates that cannot win.
        int gap = (int)c.size() > (int)name.size() ? (int)c.size() - (int)name.size() : (int)name.size() - (int)c.size();
        if (gap > bestD) continue;
        int d = levDist(name, c);
        if (d < bestD) { bestD = d; best = c; }
    }
    return "unknown name: " + name + (best.empty() ? std::string()
        : " (did you mean '" + best + "'? type 'help' for commands)");
}

// Binary gcd core shared by the variadic gcd/lcm: Euclid over fmod with a
// 0.5 cutoff so floating-point noise in the inputs cannot spin the loop.
static double gcdPair(double x, double y) {
    x = std::abs(x); y = std::abs(y);
    while (y > 0.5) { double t = std::fmod(x, y); x = y; y = t; }
    return x;
}

// Exact combinatorics: C(n,i+1) = C(n,i)*(n-i)/(i+1) and P(n,i+1) =
// P(n,i)*(n-i) stay whole at every step, so a 128-bit accumulator keeps the
// result exact while it fits (the old double loop rounded at every step and
// drifted by whole units — e.g. ncr(56,24)). On 128-bit overflow returns
// false and the caller falls back to the old double loop, preserving the
// previous behavior (including inf) for astronomically large results.
static bool ncrExact(long long n, long long r, double& out) {
    unsigned __int128 acc = 1;
    for (long long i = 0; i < r; i++) {
        unsigned __int128 f = (unsigned __int128)(unsigned long long)(n - i);
        unsigned __int128 prod = acc * f;
        if (f != 0 && prod / f != acc) return false; // product exceeded 128 bits
        acc = prod / (unsigned __int128)(unsigned long long)(i + 1); // always exact
    }
    out = (double)acc;
    return true;
}
static bool nprExact(long long n, long long r, double& out) {
    unsigned __int128 acc = 1;
    for (long long i = 0; i < r; i++) {
        unsigned __int128 f = (unsigned __int128)(unsigned long long)(n - i);
        unsigned __int128 prod = acc * f;
        if (f != 0 && prod / f != acc) return false; // product exceeded 128 bits
        acc = prod;
    }
    out = (double)acc;
    return true;
}

static double callBuiltin(Context& ctx, const std::string& name, const std::vector<double>& a) {
    int need = builtinArgCount.at(name);
    if ((int)a.size() != need) throw CalcError("function " + name + " expects " + std::to_string(need) + " argument(s)", 0);
    double a0 = a.size() > 0 ? a[0] : 0;
    double a1 = a.size() > 1 ? a[1] : 0;
    double a2 = a.size() > 2 ? a[2] : 0;
    // Angle unit conversion: argument -> radians
    auto toRad = [&ctx](double x) {
        switch (ctx.angle) {
            case Context::Angle::DEG: return x * 3.14159265358979323846 / 180.0;
            case Context::Angle::GRAD: return x * 3.14159265358979323846 / 200.0;
            default: return x;
        }
    };
    // radians -> current angle unit (for inverse trig)
    auto fromRad = [&ctx](double x) {
        switch (ctx.angle) {
            case Context::Angle::DEG: return x * 180.0 / 3.14159265358979323846;
            case Context::Angle::GRAD: return x * 200.0 / 3.14159265358979323846;
            default: return x;
        }
    };
    if (name == "sqrt") { if (a0 < 0) throw CalcError("sqrt of negative number", 0); return std::sqrt(a0); }
    if (name == "sin") return std::sin(toRad(a0));
    if (name == "cos") return std::cos(toRad(a0));
    if (name == "tan") return std::tan(toRad(a0));
    if (name == "asin") { if (a0 < -1 || a0 > 1) throw CalcError("asin out of range", 0); return fromRad(std::asin(a0)); }
    if (name == "acos") { if (a0 < -1 || a0 > 1) throw CalcError("acos out of range", 0); return fromRad(std::acos(a0)); }
    if (name == "atan") return fromRad(std::atan(a0));
    if (name == "atan2") return fromRad(std::atan2(a0, a1)); // atan2(y, x), angle unit follows ctx
    if (name == "sinh") return std::sinh(a0);
    if (name == "cosh") return std::cosh(a0);
    if (name == "tanh") return std::tanh(a0);
    if (name == "trunc") return std::trunc(a0);
    // log(x) / log(x, base) live in the variadic path of Call::eval now.
    if (name == "ln") { if (a0 <= 0) throw CalcError("ln of non-positive number", 0); return std::log(a0); }
    if (name == "exp") return std::exp(a0);
    if (name == "abs") return std::abs(a0);
    if (name == "floor") return std::floor(a0);
    if (name == "ceil") return std::ceil(a0);
    if (name == "round") return std::round(a0);
    if (name == "pow") return std::pow(a0, a1);
    if (name == "mod") {
        if (a1 == 0.0) throw CalcError("modulo by zero", 0);
        return a0 - a1 * std::floor(a0 / a1);
    }
    if (name == "hypot") return std::hypot(a0, a1);
    if (name == "log2") { if (a0 <= 0) throw CalcError("log2 of non-positive number", 0); return std::log2(a0); }
    if (name == "gamma") {
        // Gamma extends factorial (gamma(n+1) = n!), but has simple poles at
        // 0 and the negative integers — there the value is undefined.
        if (std::isfinite(a0) && a0 <= 0 && a0 == std::floor(a0))
            throw CalcError("gamma has poles at non-positive integers", 0);
        return std::tgamma(a0);
    }
    if (name == "cot") { double t = std::tan(toRad(a0)); if (t == 0.0) throw CalcError("cot of a zero tangent point", 0); return 1.0 / t; }
    if (name == "csc") { double t = std::sin(toRad(a0)); if (t == 0.0) throw CalcError("csc of a zero sine point", 0); return 1.0 / t; }
    if (name == "sec") { double t = std::cos(toRad(a0)); if (t == 0.0) throw CalcError("sec of a zero cos point", 0); return 1.0 / t; }
    // gcd/lcm are variadic — folded over gcdPair in Call::eval
    // min/max are variadic — handled in Call::eval
    if (name == "clamp") { return (a0 < a1) ? a1 : (a0 > a2 ? a2 : a0); }
    if (name == "sign") return (a0 > 0) - (a0 < 0) + 0.0;
    if (name == "ncr") {
        if (a0 < 0 || a1 < 0 || a0 < a1 || a0 != std::floor(a0) || a1 != std::floor(a1)) throw CalcError("ncr: n and r must be non-negative integers, n >= r", 0);
        if (a0 > 9007199254740992.0) throw CalcError("ncr: n too large", 0);
        double r = std::min(a1, a0 - a1); // C(n, r) === C(n, n - r)
        if (r > 1e6) throw CalcError("ncr: r too large", 0);
        double out = 0;
        if (ncrExact((long long)a0, (long long)r, out)) return out;
        out = 1; // 128-bit overflow: old double loop, same behavior as before
        for (long long i = 0; i < (long long)r; i++) { out *= (a0 - (double)i); out /= ((double)i + 1.0); }
        return out;
    }
    if (name == "npr") {
        if (a0 < 0 || a1 < 0 || a0 < a1 || a0 != std::floor(a0) || a1 != std::floor(a1)) throw CalcError("npr: n and r must be non-negative integers, n >= r", 0);
        if (a1 > 1e6) throw CalcError("npr: r too large", 0);
        if (a0 <= 9007199254740992.0) {
            double out = 0;
            if (nprExact((long long)a0, (long long)a1, out)) return out;
        }
        // n beyond exact-integer range or 128-bit overflow: old double loop.
        double out = 1;
        for (long long i = 0; i < (long long)a1; i++) out *= (a0 - (double)i);
        return out;
    }
    if (name == "fact") { if (a0 < 0 || a0 != std::floor(a0) || a0 > 170) throw CalcError("fact: n must be a non-negative integer <= 170", 0); return factorial(a0); }
    if (name == "normpdf" || name == "normcdf") {
        if (!std::isfinite(a0) || !std::isfinite(a1) || !std::isfinite(a2) || a2 <= 0.0) throw CalcError(name + " requires finite args and a positive stddev", 0);
        double z = (a0 - a1) / a2;
        if (name == "normpdf") return std::exp(-0.5 * z * z) / (a2 * std::sqrt(2.0 * std::acos(-1.0)));
        return 0.5 * (1.0 + std::erf((a0 - a1) / (a2 * std::sqrt(2.0))));
    }
    if (name == "binompdf" || name == "binomcdf") {
        if (!std::isfinite(a0) || !std::isfinite(a1) || !std::isfinite(a2) || a2 < 0.0 || a2 > 1.0) throw CalcError(name + " requires k, n and 0 <= p <= 1", 0);
        long long n = wholeArg(a1, 1000000ULL), k = wholeArg(a0, 1000000ULL);
        if (k > n) throw CalcError(name + " requires k <= n", 0);
        if (a2 == 0.0) return (name == "binompdf") ? (k == 0 ? 1.0 : 0.0) : 1.0;
        if (a2 == 1.0) return (name == "binompdf") ? (k == n ? 1.0 : 0.0) : (k == n ? 1.0 : 0.0);
        if (name == "binompdf") {
            double logTerm = std::lgamma(n + 1.0) - std::lgamma(k + 1.0) - std::lgamma(n - k + 1.0)
                           + k * std::log(a2) + (n - k) * std::log1p(-a2);
            return logTerm > -745.0 ? std::exp(logTerm) : 0.0;
        }
        double term = std::exp(n * std::log1p(-a2));
        double sum = term;
        double ratio = a2 / (1.0 - a2);
        for (long long i = 1; i <= k; ++i) {
            term *= (n - i + 1) / (double)i * ratio;
            sum += term;
        }
        return std::min(1.0, std::max(0.0, sum));
    }
    if (name == "poissonpdf" || name == "poissoncdf") {
        if (!std::isfinite(a0) || !std::isfinite(a1) || a1 <= 0.0) throw CalcError(name + " requires k and a positive lambda", 0);
        long long k = wholeArg(a0, 1000000ULL);
        if (name == "poissonpdf") return std::exp(k * std::log(a1) - a1 - std::lgamma(k + 1.0));
        return poissonSumHelper(a0, a1);
    }
    if (name == "logistic") return 1.0 / (1.0 + std::exp(-a0));
    if (name == "erf") return std::erf(a0);
    if (name == "det2") {
        // rows: a b / c d  ->  a*d - b*c (arity is enforced above: exactly 4)
        return a[0] * a[3] - a[1] * a[2];
    }
    if (name == "det3") {
        // rows: a b c / d e f / g h i
        return a[0]*a[4]*a[8] + a[1]*a[5]*a[6] + a[2]*a[3]*a[7]
             - a[2]*a[4]*a[6] - a[1]*a[3]*a[8] - a[0]*a[5]*a[7];
    }
    if (name == "divcount") return (double)divcountHelper(a0);
    if (name == "totient") return totientHelper(a0);
    if (name == "modpow") return modpowHelper(a0, a1, a2);
    if (name == "floordiv") {
        if (a1 == 0.0) throw CalcError("floordiv by zero", 0);
        return std::floor(a0 / a1);
    }
    if (name == "ceildiv") {
        if (a1 == 0.0) throw CalcError("ceildiv by zero", 0);
        return std::ceil(a0 / a1);
    }
    if (name == "cbrt") return std::cbrt(a0);
    if (name == "asinh") return std::asinh(a0);
    if (name == "acosh") { if (a0 < 1) throw CalcError("acosh of value less than 1", 0); return std::acosh(a0); }
    if (name == "atanh") { if (a0 < -1 || a0 >= 1) throw CalcError("atanh out of (-1, 1)", 0); return std::atanh(a0); }
    if (name == "isprime") { if (std::abs(a0) > 1e12) throw CalcError("isprime out of range", 0); if (a0 != std::floor(a0)) throw CalcError("isprime expects an integer", 0); long long n = (long long)std::floor(std::abs(a0)); if (n < 2) return 0.0; if (n == 2) return 1.0; if ((n & 1) == 0) return 0.0; for (long long d = 3; d <= n / d; d += 2) { if (n % d == 0) return 0.0; } return 1.0; }
    if (name == "nextprime") { if (std::abs(a0) > 1e12) throw CalcError("nextprime out of range", 0); long long n = (long long)std::floor(std::abs(a0)) + 1; if (n <= 2) return 2.0; if ((n & 1) == 0) n++; while (!isprime_helper(n)) { n += 2; if (n > 1000000000000) throw CalcError("nextprime out of range", 0); } return (double)n; }
    if (name == "prevprime") { if (std::abs(a0) > 1e12) throw CalcError("prevprime out of range", 0); if (a0 < 2) throw CalcError("prevprime: no prime strictly before argument", 0); long long n = (long long)std::ceil(a0) - 1; if (n < 2) { throw CalcError("prevprime: no prime strictly before argument", 0); } if (n == 2) return 2.0; if ((n & 1) == 0) n--; while (!isprime_helper(n)) { n -= 2; if (n < 2) throw CalcError("prevprime: no prime strictly before argument", 0); } return (double)n; }
    throw CalcError(suggestName(name, ctx), 0);
}

double Var::eval(Context& ctx) const { return ctx.lookup(name_, col_); }

double BinOp::eval(Context& ctx) const {
    EvalDepthGuard guard(ctx);
    if (op_ == '=') {
        double rv = r_->eval(ctx);
        return rv; // side effects handled by evalStmt
    }
    double lv = l_->eval(ctx);
    double rv = r_->eval(ctx);
    switch (op_) {
        case '+': {
            if (r_->isPercent()) return lv + lv * r_->percentBase(ctx);
            return lv + rv;
        }
        case '-': {
            if (r_->isPercent()) return lv - lv * r_->percentBase(ctx);
            return lv - rv;
        }
        case '*': return lv * rv;
        case '/': {
            if (rv == 0.0) throw CalcError("division by zero", 0);
            return lv / rv;
        }
        case '^': return std::pow(lv, rv);
        default: throw CalcError("unknown operator", 0);
    }
}

double UnaryOp::eval(Context& ctx) const {
    EvalDepthGuard guard(ctx);
    if (op_ == '-') return -operand_->eval(ctx);
    throw CalcError("unknown unary operator", 0);
}

double PostfixOp::eval(Context& ctx) const {
    EvalDepthGuard guard(ctx);
    double v = operand_->eval(ctx);
    if (kind_ == '!') return factorial(v);
    return v / 100.0;
}

double Call::eval(Context& ctx) const {
    EvalDepthGuard guard(ctx);
    std::vector<double> argVals;
    argVals.reserve(args_.size());
    for (auto& a : args_) argVals.push_back(a->eval(ctx));

    auto bf = builtinArgCount.find(name_);
    if (bf != builtinArgCount.end()) return callBuiltin(ctx, name_, argVals);

    if (specialFuns.count(name_)) {
        if (argVals.empty()) throw CalcError("function " + name_ + " expects at least 1 argument", 0);
        if (name_ == "mean") {
            double s = 0;
            for (double v : argVals) s += v;
            return s / (double)argVals.size();
        }
        if (name_ == "gcd" || name_ == "lcm") {
            // Pairwise fold; any zero argument makes the lcm zero.
            if (name_ == "gcd") {
                double g = std::abs(argVals[0]);
                for (size_t i = 1; i < argVals.size(); i++) g = gcdPair(g, argVals[i]);
                return g;
            }
            for (double v : argVals) if (v == 0.0) return 0.0;
            double l = std::abs(argVals[0]);
            for (size_t i = 1; i < argVals.size(); i++) {
                double g = gcdPair(l, argVals[i]);
                l = (g == 0.0) ? 0.0 : std::abs(l * argVals[i]) / g;
            }
            return l;
        }
        if (name_ == "log") {
            if (argVals.size() == 1) {
                if (argVals[0] <= 0) throw CalcError("log of non-positive number", 0);
                return std::log10(argVals[0]);
            }
            if (argVals.size() > 2) throw CalcError("function log takes log(x) or log(x, base)", 0);
            if (argVals[0] <= 0) throw CalcError("log of non-positive number", 0);
            if (argVals[1] <= 0 || argVals[1] == 1.0) throw CalcError("log base must be positive and not 1", 0);
            return std::log(argVals[0]) / std::log(argVals[1]);
        }
        double r = argVals[0];
        for (size_t i = 1; i < argVals.size(); i++)
            r = (name_ == "min") ? std::min(r, argVals[i]) : std::max(r, argVals[i]);
        return r;
    }

    // User functions come BEFORE the variable implicit-multiplication check:
    // a defined function must not be shadowed by a same-named variable
    // (`f(x)=x^2; f=5` still calls f — the old order let f(3) become 5*3).
    // Parameter frame, depth cap 64. The guard restores the frame and depth
    // even when the body throws (e.g. sqrt of a negative) — otherwise every
    // failed call permanently leaks a stack frame.
    auto ff = ctx.funcs.find(name_);
    if (ff != ctx.funcs.end()) {
        const UserFunc& uf = ff->second;
        if ((int)argVals.size() != (int)uf.params.size())
            throw CalcError("function " + name_ + " expects " + std::to_string(uf.params.size()) + " argument(s)", col_);
        if (ctx.callDepth >= 64) throw CalcError("recursion too deep", 0);
        ctx.callDepth++;
        ctx.pushFrame();
        struct FrameGuard {
            Context& c;
            ~FrameGuard() { c.popFrame(); c.callDepth--; }
        } guard{ctx};
        for (size_t i = 0; i < uf.params.size(); i++) ctx.setVar(uf.params[i], argVals[i]);
        return uf.body->eval(ctx);
    }

    // implicit multiplication: variable followed by parenthesized args, e.g. x(3) = x * 3
    // (only reached when no user function owns the name)
    for (auto it = ctx.locals.rbegin(); it != ctx.locals.rend(); ++it) {
        auto lf = it->find(name_);
        if (lf != it->end()) {
            double r = lf->second;
            for (double a : argVals) r *= a;
            return r;
        }
    }
    auto vf = ctx.vars.find(name_);
    if (vf != ctx.vars.end()) {
        double r = vf->second;
        for (double a : argVals) r *= a;
        return r;
    }

    throw CalcError(suggestName(name_, ctx), col_);
}

double evalStmt(const std::string& input, Context& ctx) {
    Parser parser(input);
    auto expr = parser.parse();

    const BinOp* b = dynamic_cast<const BinOp*>(expr.get());
    if (b && b->op() == '=') {
        if (auto* v = dynamic_cast<Var*>(b->left())) {
            if (ctx.isBuiltin(v->name()))
                throw CalcError("cannot assign to built-in constant: " + v->name(), 0);
            // Function names are not assignable either: sqrt(4) keeps calling
            // the builtin, so a variable of the same name would silently mean
            // two different things (bare `sqrt` vs `sqrt(...)`).
            if (builtinArgCount.count(v->name()) || specialFuns.count(v->name()))
                throw CalcError("cannot assign to built-in function: " + v->name(), 0);
            double val = b->right()->eval(ctx);
            ctx.setVar(v->name(), val);
            ctx.vars["ans"] = val;
            return val;
        }
        if (auto* call = dynamic_cast<Call*>(b->left())) {
            // A built-in name can never be reached through ctx.funcs (Call::eval
            // checks builtins/specialFuns first), so accepting the definition would
            // leave a dead function the user thinks is active.
            const std::string& fname = call->name();
            if (ctx.isBuiltin(fname) || builtinArgCount.count(fname) || specialFuns.count(fname))
                throw CalcError("cannot redefine built-in: " + fname, 0);
            std::vector<std::string> params;
            for (auto& a : call->args()) {
                auto* var = dynamic_cast<Var*>(a.get());
                if (!var) throw CalcError("function parameters must be identifiers", 0);
                params.push_back(var->name());
            }
            ctx.funcs[fname] = {std::move(params), b->right()->clone()};
            return 0.0;
        }
        throw CalcError("invalid assignment target", 0);
    }

    double result = expr->eval(ctx);
    ctx.vars["ans"] = result;
    return result;
}

double evalLine(const std::string& input, Context& ctx) {
    double last = 0.0;
    size_t start = 0;
    while (true) {
        size_t sc = input.find(';', start);
        std::string stmt = (sc == std::string::npos) ? input.substr(start) : input.substr(start, sc - start);
        size_t a = stmt.find_first_not_of(" \t\r\n");
        size_t b = stmt.find_last_not_of(" \t\r\n");
        if (a != std::string::npos) {
            // Parser columns are 1-based inside the trimmed statement; shift
            // them onto the full line so the caret lands on the right token
            // for statements after the first ("1+1; zz" must underline zz).
            size_t offset = start + a;
            stmt = stmt.substr(a, b - a + 1);
            try {
                last = evalStmt(stmt, ctx);
            } catch (CalcError e) {
                if (e.col > 0) e.col += offset;
                throw e; // not `throw;` — that would rethrow the ORIGINAL object, losing the offset
            }
        }
        if (sc == std::string::npos) break;
        start = sc + 1;
    }
    return last;
}

bool hasStatements(const std::string& input) {
    return input.find_first_not_of(" \t\r\n;") != std::string::npos;
}

std::map<std::string, int> builtinFunctionTable() {
    std::map<std::string, int> table = builtinArgCount;
    for (const auto& name : specialFuns) table[name] = -1; // variadic
    return table;
}

// ---------- formatting ----------

// %g switches to exponent form once it thinks a number is "extreme". The
// display law wants bare decimals wherever a plain reading is sane, and the
// --eval contract wants machine-readable bare numbers, so expand the mantissa
// back into positional notation. Returns the input unchanged when expansion
// would be longer than the exponent form (or absurdly wide).
static std::string expandExponent(std::string s) {
    auto epos = s.find('e');
    if (epos == std::string::npos) epos = s.find('E');
    if (epos == std::string::npos) return s;

    int exp = 0;
    try { exp = std::stoi(s.substr(epos + 1)); } catch (...) { return s; }
    std::string mant = s.substr(0, epos);
    bool neg = !mant.empty() && mant[0] == '-';
    if (neg) mant.erase(0, 1);

    auto dot = mant.find('.');
    std::string digits = (dot == std::string::npos) ? mant : mant.substr(0, dot) + mant.substr(dot + 1);
    int point = (dot == std::string::npos ? static_cast<int>(mant.size()) : static_cast<int>(dot)) + exp;

    std::string out;
    if (point <= 0) {
        out = "0." + std::string(static_cast<size_t>(-point), '0') + digits;
    } else if (point >= static_cast<int>(digits.size())) {
        out = digits + std::string(static_cast<size_t>(point) - digits.size(), '0');
    } else {
        out = digits.substr(0, static_cast<size_t>(point)) + "." + digits.substr(static_cast<size_t>(point));
    }
    if (out.find('.') != std::string::npos) {
        while (!out.empty() && out.back() == '0') out.pop_back();
        if (!out.empty() && out.back() == '.') out.pop_back();
    }
    if (out.empty() || out == "0") return "0";
    // Keep the exponent form when the expansion would be unwieldy.
    if (out.size() + (neg ? 1 : 0) > 24) return s;
    return (neg ? "-" : "") + out;
}

std::string formatNumber(double v) {
    if (std::isnan(v) || std::isinf(v)) return std::isnan(v) ? "nan" : (v < 0 ? "-inf" : "inf");
    if (v == 0) return "0"; // never "-0"
    // Integers print in full up to the exact long long range; %.12g silently
    // rounds anything past 12 significant digits into exponent form.
    if (v == std::floor(v) && std::abs(v) < 9.2e18) {
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.0f", v);
        return buf;
    }
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.12g", v);
    std::string s(buf);
    if (s.find('.') != std::string::npos &&
        s.find('e') == std::string::npos && s.find('E') == std::string::npos) {
        size_t end = s.find_last_not_of('0');
        if (end != std::string::npos && s[end] == '.') end--;
        if (end != std::string::npos) s = s.substr(0, end + 1);
    } else {
        s = expandExponent(s);
    }
    return s;
}
