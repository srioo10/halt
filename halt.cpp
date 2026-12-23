// halt: a debugger for language models. See DESIGN.md.
#include "llama.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <random>
#include <regex>
#include <sstream>
#include <string>
#include <vector>
using std::string; using std::vector;
using Tokens = vector<llama_token>;

static double now() { return ggml_time_us() / 1e6; }
[[noreturn]] static void die(const string & why) { fprintf(stderr, "halt: %s\n", why.c_str()); exit(1); }

// ---------- the mind: a list of tokens, and a memory that follows it ----------

struct Mind {
    static constexpr int FORKS = 16, BATCH = 512, GAP = 48, KEEP = 32;      // copies at once, tokens per read, tokens between snapshots, snapshots kept
    llama_model * model; llama_context * ctx; llama_memory_t mem; const llama_vocab * vocab; llama_batch_ext * batch;
    int words, room; bool rewinds = true;                                   // can its memory simply drop its last words?
    Tokens seen;                                                            // what is in memory right now, sequence 0
    std::map<int, vector<uint8_t>> snaps;                                   // the part of memory that can't drop words, by how many tokens it had read
    vector<int> stops;                                                      // places worth a snapshot because the next reads start there
    vector<float> next;                                                     // scores for the token after `seen`
    long read = 0;                                                          // tokens read so far, to see what a command costs

    Mind(const string & path, int n_ctx, int threads) {
        llama_log_set([](ggml_log_level l, const char * t, void *) { if (l == GGML_LOG_LEVEL_ERROR) fputs(t, stderr); }, nullptr); llama_backend_init();
        auto mp = llama_model_default_params(); mp.n_gpu_layers = 0; model = llama_model_load_from_file(path.c_str(), mp); if (!model) die("can't load " + path);
        auto cp = llama_context_default_params(); cp.n_ctx = room = n_ctx; cp.n_batch = cp.n_ubatch = BATCH; cp.n_seq_max = FORKS + 1; cp.kv_unified = true; cp.n_threads = cp.n_threads_batch = threads;
        ctx = llama_init_from_model(model, cp); if (!ctx) die("not enough memory for this model");
        mem = llama_get_memory(ctx); vocab = llama_model_get_vocab(model); words = llama_vocab_n_tokens(vocab); batch = llama_batch_ext_init(ctx);
        rewinds = !(llama_model_is_hybrid(model) || llama_model_is_recurrent(model));
    }
    Tokens split(const string & s) const {
        Tokens t(s.size() + 8); int n = llama_tokenize(vocab, s.data(), s.size(), t.data(), t.size(), false, true); if (n < 0) die("can't split this text into tokens"); t.resize(n); return t;
    }
    string text(llama_token t) const { char b[256]; int n = llama_token_to_piece(vocab, t, b, sizeof b, 0, true); return string(b, std::max(n, 0)); }
    string text(const Tokens & t, int from = 0, int to = -1) const { string s; for (int i = from; i < (to < 0 ? (int) t.size() : to); i++) s += text(t[i]); return s; }
    bool special(llama_token t) const { return llama_vocab_is_control(vocab, t) || llama_vocab_is_eog(vocab, t); }

    void put(int seq, int pos, llama_token t, bool score) {
        int i = llama_batch_ext_add_token(batch, seq, t); llama_pos p = pos; if (i < 0 || !llama_batch_ext_set_pos(batch, i, &p) || !llama_batch_ext_set_output_logits(batch, i, score)) die("the engine refused a token");
    }
    void go() { if (int e = llama_process(ctx, LLAMA_PROCESS_TYPE_DECODE, batch)) die(e == 1 ? "the text no longer fits, start with a larger -c" : "the engine failed to read"); }

    void snap() {
        if (rewinds || snaps.count(seen.size())) return;
        vector<uint8_t> d(llama_state_seq_get_size_ext(ctx, 0, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY)); if (llama_state_seq_get_data_ext(ctx, d.data(), d.size(), 0, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY) != d.size()) die("couldn't save the model's memory");
        snaps[seen.size()] = std::move(d);
        if (snaps.size() > KEEP) { int odd = 0; for (auto it = snaps.begin(); it != std::prev(snaps.end());) it = odd++ % 2 ? snaps.erase(it) : std::next(it); }
    }
    // Forget everything after the first n tokens, or a little more if the nearest snapshot is earlier.
    void rewind(int n) {
        if (n >= (int) seen.size()) return;
        snaps.erase(snaps.upper_bound(n), snaps.end());
        if (n && rewinds) { if (!llama_memory_seq_rm(mem, 0, n, -1)) die("couldn't rewind"); }
        else if (n && !snaps.empty()) {
            auto & [at, d] = *snaps.rbegin(); n = at;
            if (llama_state_seq_set_data_ext(ctx, d.data(), d.size(), 0, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY) != d.size() || !llama_memory_seq_rm(mem, 0, n, -1)) die("couldn't put the model's memory back");
        } else { n = 0; llama_memory_seq_rm(mem, 0, -1, -1); }
        seen.resize(n);
    }
    // Put a copy of the memory aside, and get it back later without reading anything again.
    struct Parked { Tokens seen; std::map<int, vector<uint8_t>> snaps; vector<float> next; bool there = false; } parked;
    void park() { parked.there = (int) seen.size() * 2 < room; if (!parked.there) return; llama_memory_seq_rm(mem, FORKS, -1, -1); llama_memory_seq_cp(mem, 0, FORKS, -1, -1); parked.seen = seen; parked.snaps = snaps; parked.next = next; }
    void unpark(bool last = false) {
        if (!parked.there) return; llama_memory_seq_rm(mem, 0, -1, -1); llama_memory_seq_cp(mem, FORKS, 0, -1, -1); seen = parked.seen; snaps = parked.snaps; next = parked.next; if (last) { llama_memory_seq_rm(mem, FORKS, -1, -1); parked = {}; }
    }
    vector<float> chances(const float * s, float temp) const {
        vector<float> p(s, s + words); float top = *std::max_element(p.begin(), p.end()); double sum = 0; for (auto & x : p) sum += x = std::exp((x - top) / temp); for (auto & x : p) x /= sum; return p;
    }
    double logp(const float * s, llama_token t) const { float top = *std::max_element(s, s + words); double sum = 0; for (int i = 0; i < words; i++) sum += std::exp(s[i] - top); return s[t] - top - std::log(sum); }

    // Make memory hold exactly this list. Returns how likely the model finds the tokens from `scored` on, as a sum of logs.
    double be(const Tokens & want, int scored = -1) {
        if (want.empty()) die("nothing to read"); if ((int) want.size() > room - 8) die("the text doesn't fit, start with a larger -c"); if (scored < 0) scored = want.size();
        int same = 0; while (same < (int) std::min(seen.size(), want.size()) && seen[same] == want[same]) same++;
        if (same == (int) want.size() && same == (int) seen.size() && scored >= same) return 0;
        rewind(std::max(0, std::min({same, (int) want.size() - 1, scored - 1}))); double sum = 0;
        while (seen.size() < want.size()) {
            int a = seen.size(), z = std::min<int>(want.size(), a + BATCH);
            if (!rewinds) for (int i = a + GAP; i < z; i++) if (text(want[i - 1]).find('\n') != string::npos) { z = i; break; }                            // stop at a line start to take a snapshot
            if (!rewinds) for (int i : stops) if (i > a && i < z) z = i;
            llama_batch_ext_clear(batch); for (int i = a; i < z; i++) put(0, i, want[i], i + 1 >= scored || i + 1 == (int) want.size()); go(); read += z - a;
            for (int i = std::max(a, scored - 1); i < z && i + 1 < (int) want.size(); i++) sum += logp(llama_get_logits_ith(ctx, i - a), want[i + 1]);
            if (z == (int) want.size()) { const float * s = llama_get_logits_ith(ctx, z - a - 1); next.assign(s, s + words); }
            seen.insert(seen.end(), want.begin() + a, want.begin() + z); snap();
        }
        return sum;
    }
};

// ---------- the debugger ----------

struct Line { int from, to; bool read; };                                   // tokens [from, to), and whether the model read it (or wrote it)

struct Halt {
    Mind m; Tokens now_; int answer = 0;                                    // everything so far, and where the model's own words begin
    float temp = 0, unsure = 0; vector<std::pair<string, std::regex>> breaks; std::mt19937 dice{1}; int checked = 0;
    Halt(const string & path, int ctx, int threads) : m(path, ctx, threads) {}

    void load(const string & s) { now_ = m.split(s); answer = checked = now_.size(); m.be(now_); }
    bool over() const { return (int) now_.size() > answer && llama_vocab_is_eog(m.vocab, now_.back()); }
    vector<Line> lines() const {
        vector<Line> out; int a = 0; for (int i = 0; i < (int) now_.size(); i++) if (i + 1 == (int) now_.size() || i + 1 == answer || m.text(now_[i]).find('\n') != string::npos) { out.push_back({a, i + 1, i < answer}); a = i + 1; } return out;
    }
    llama_token pick(const float * s, float t, std::mt19937 & d) const {
        if (t <= 0) return std::max_element(s, s + m.words) - s; auto p = m.chances(s, t); double r = std::uniform_real_distribution<>(0, 1)(d); for (int i = 0; i < m.words; i++) if ((r -= p[i]) <= 0) return i; return std::max_element(p.begin(), p.end()) - p.begin();
    }
    // One token. Says why it stopped, or nothing.
    string step(bool heed = true) {
        if (over()) return "it has finished"; m.be(now_);
        if (heed && unsure > 0) { auto p = m.chances(m.next.data(), 1); float top = *std::max_element(p.begin(), p.end()); if (top < unsure) { char b[80]; snprintf(b, sizeof b, "it hesitates: its best word has a %.0f%% chance", top * 100); return b; } }
        now_.push_back(pick(m.next.data(), temp, dice)); if (over()) return "it has finished";
        if (heed) { string s = m.text(now_, checked); for (auto & [name, re] : breaks) if (std::regex_search(s, re)) { checked = now_.size(); return "breakpoint /" + name + "/"; } }
        return "";
    }
    string go(int most, bool show) {
        for (int i = 0; i < most; i++) { size_t had = now_.size(); string why = step(); if (show && now_.size() > had && !over()) { fputs(m.text(now_.back()).c_str(), stdout); fflush(stdout); } if (!why.empty()) return why; } return "that's " + std::to_string(most) + " tokens";
    }

    struct Cause { int line; double drop; }; struct Why { vector<Cause> lines; double all = 0; int tries = 0, first = -1; string instead; };
    Tokens without(const vector<Line> & ls, const vector<int> & gone, int upto) const {
        Tokens t; size_t g = 0; for (int i = 0; i < (int) ls.size() && ls[i].from < upto; i++) { if (g < gone.size() && gone[g] == i) { g++; continue; } t.insert(t.end(), now_.begin() + ls[i].from, now_.begin() + std::min(ls[i].to, upto)); } return t;
    }
    // Which lines it read made it write tokens [from, to)? Take lines out, read again, and see how much less likely the same words get.
    Why why(int from, int to) {
        Why w; auto ls = lines(); vector<int> all; Tokens target(now_.begin() + from, now_.begin() + to);
        int opening = answer; while (opening > 0 && !m.special(now_[opening - 1])) opening--;                       // the chat format's own start of the answer isn't something it read
        for (int i = 0; i < (int) ls.size(); i++) { bool plain = ls[i].read && ls[i].to <= opening && !m.text(now_, ls[i].from, ls[i].to - 1).empty(); for (int k = ls[i].from; k < ls[i].to; k++) plain = plain && !m.special(now_[k]); if (plain) all.push_back(i); }
        auto likely = [&](const vector<int> & gone) { Tokens x = without(ls, gone, from); int at = x.size(); x.insert(x.end(), target.begin(), target.end()); w.tries++; if (!all.empty()) m.stops = {ls[all[0]].from, at}; double p = m.be(x, at); m.stops.clear(); return p; };
        double base = likely({}); if (all.empty()) return w; m.park(); std::map<int, double> drops;
        auto only = [&](const vector<int> & kept) { vector<int> gone; for (int l : all) if (!std::count(kept.begin(), kept.end(), l)) gone.push_back(l); return likely(gone); };
        auto drop = [&](const vector<int> & gone) { m.unpark(); return base - likely(gone); };
        auto parts = [](const vector<int> & v, int n) { vector<vector<int>> out; n = std::min<int>(n, v.size()); for (int i = 0; i < n; i++) out.push_back({v.begin() + v.size() * i / n, v.begin() + v.size() * (i + 1) / n}); return out; };
        // Suspects are cheap to find: show it one part of the text at a time, and see which part alone makes the same words likely.
        double none = only({}); w.all = base - none; vector<std::pair<double, vector<int>>> found; for (auto & part : parts(all, 6)) found.push_back({only(part), part});
        auto by = [](auto & a, auto & b) { return a.first > b.first; }; std::sort(found.begin(), found.end(), by); vector<std::pair<double, int>> suspects;
        for (size_t i = 0; i < found.size() && i < 2 && (i == 0 || found[i].first > found[0].first - 3); i++) for (int l : found[i].second) suspects.push_back({found[i].second.size() == 1 ? found[i].first : only({l}), l});
        std::sort(suspects.begin(), suspects.end(), by); suspects.resize(std::min<size_t>(2, suspects.size()));
        // The proof isn't: take a suspect out of the whole text and read what follows it again.
        auto keep = [&](int l) { drops[l] = drop({l}); if (w.first < 0 || drops[l] > drops[w.first]) { w.first = l; w.instead = instead(l, from, 40); } };
        for (auto & [_, l] : suspects) { keep(l); if (drops[l] > 0.6 * w.all) break; }                    // this line alone explains most of it
        std::function<void(vector<int>)> look = [&](vector<int> part) {                                  // no suspect explains it: take out everything, part by part, and go into the parts that matter
            vector<std::pair<double, vector<int>>> cut; for (auto & x : parts(part, 6)) { cut.push_back({drop(x), x}); if (x.size() == 1 && !drops.count(x[0])) keep(x[0]); }
            std::sort(cut.begin(), cut.end(), by); for (size_t i = 0; i < cut.size(); i++) if (cut[i].second.size() > 1 && (i == 0 || (i == 1 && cut[i].first > cut[0].first / 2)) && cut[i].first > 0.5) look(cut[i].second);
        };
        double best = -1e9; for (auto [_, d] : drops) best = std::max(best, d); if (w.all > 1 && best < std::min(w.all / 3, 3.0)) look(all);
        m.unpark(true);
        for (auto [l, d] : drops) w.lines.push_back({l, d}); std::sort(w.lines.begin(), w.lines.end(), [](auto & a, auto & b) { return a.drop > b.drop; }); return w;
    }
    // What it would write from token `from` if it had never read this line.
    string instead(int line, int from, int most) {
        Tokens x = without(lines(), {line}, from); string out; int at = x.size(); for (int i = 0; i < most; i++) { m.be(x); x.push_back(pick(m.next.data(), 0, dice)); if (llama_vocab_is_eog(m.vocab, x.back())) break; } out = m.text(x, at); return out;
    }
    // Play this moment n times. Returns what each future wrote.
    vector<string> futures(int n, float t, int most) {
        vector<string> out; m.be(now_);
        while ((int) out.size() < n) {
            int k = std::min<int>(Mind::FORKS, n - out.size()), left = k; vector<string> s(k); vector<vector<float>> p(k, m.next); vector<bool> done(k); vector<int> row(k);
            for (int i = 0; i < k; i++) llama_memory_seq_cp(m.mem, 0, i + 1, -1, -1);
            for (int step = 0; step < most && left; step++) {
                llama_batch_ext_clear(m.batch); int r = 0;
                for (int i = 0; i < k; i++) if (!done[i]) { llama_token w = pick(p[i].data(), t, dice); if (llama_vocab_is_eog(m.vocab, w)) { done[i] = true; left--; continue; } s[i] += m.text(w); m.put(i + 1, now_.size() + step, w, true); row[i] = r++; }
                if (!r) break; m.go(); m.read += r; for (int i = 0; i < k; i++) if (!done[i]) { const float * q = llama_get_logits_ith(m.ctx, row[i]); p[i].assign(q, q + m.words); }
            }
            for (int i = 0; i < k; i++) { llama_memory_seq_rm(m.mem, i + 1, -1, -1); out.push_back(s[i]); }
        }
        return out;
    }
};

// ---------- the prompt you type at ----------

static string flat(string s) { string o; for (char c : s) o += c == '\n' ? "\\n" : string(1, c); return o; }
static string cut(const string & s, size_t n) { return s.size() <= n ? s : s.substr(0, n) + "..."; }
// The engine rounds a little differently each time it reads in other pieces, so one digit is all that's certain.
static string times(double logs) {
    if (logs > std::log(1e6)) return "over a million times"; if (logs < std::log(1.5)) return "hardly"; double x = std::exp(logs), ten = std::pow(10, std::floor(std::log10(x))); x = std::round(x / ten) * ten;
    string n = std::to_string((long) x); for (int i = (int) n.size() - 3; i > 0; i -= 3) n.insert(i, ","); return "about " + n + " times";
}
static const char * HELP =
    "run | c          go on until it ends or a breakpoint hits\ns [n]            step n tokens          n        to the end of the line\nback [n]         take back n tokens     p        what it might say next\nl [a b]          the text, by line\n"
    "b /text/         stop when it writes this               b unsure 0.4   stop when it hesitates\nset temp 0.8     how daring it is       set seed 7\ndel N | edit N text      change a line it read, its answer starts again\nsay text         put words in its mouth\n"
    "why [a b]        which lines made it write its last line, or lines a to b\nfutures N [/text/] [at 0 0.5 1]      play this moment N times\nq\n";

int main(int argc, char ** argv) {
    string model, file; int ctx = 8192, threads = 6; for (int i = 1; i < argc; i++) { string a = argv[i]; if (a == "-m" && i + 1 < argc) model = argv[++i]; else if (a == "-c" && i + 1 < argc) ctx = atoi(argv[++i]); else if (a == "-t" && i + 1 < argc) threads = atoi(argv[++i]); else file = a; }
    if (model.empty() || file.empty()) die("usage: halt -m model.gguf [-c context] [-t threads] prompt.txt"); std::ifstream f(file); if (!f) die("can't read " + file); std::stringstream b; b << f.rdbuf();
    Halt h(model, ctx, threads); double t = now(); h.load(b.str()); printf("read %zu tokens in %.1f s. type help\n", h.now_.size(), now() - t);
    for (string in; printf("(halt) "), fflush(stdout), std::getline(std::cin, in);) {
        std::istringstream w(in); string c; w >> c; auto rest = [&] { string r; std::getline(w >> std::ws, r); return r; }; auto stop = [&](const string & why) { printf("\n[%s]\n", why.c_str()); };
        try {
            if (c.empty()) continue; else if (c == "q" || c == "quit") break; else if (c == "help" || c == "h") fputs(HELP, stdout);
            else if (c == "run" || c == "c" || c == "continue") stop(h.go(2000, true));
            else if (c == "s" || c == "step") { int n = 1; w >> n; stop(h.go(std::max(n, 1), true)); }
            else if (c == "n" || c == "next") { string why; while (why.empty()) { size_t had = h.now_.size(); why = h.step(); if (h.now_.size() > had && !h.over()) { string s = h.m.text(h.now_.back()); fputs(s.c_str(), stdout); if (why.empty() && s.find('\n') != string::npos) why = "end of the line"; } } stop(why); }
            else if (c == "back") { int n = 1; w >> n; n = std::clamp<int>(n, 0, h.now_.size() - h.answer); h.now_.resize(h.now_.size() - n); h.checked = std::min<int>(h.checked, h.now_.size()); h.m.be(h.now_); printf("took back %d, it now ends with: %s\n", n, flat(h.m.text(h.now_, std::max<int>(0, h.now_.size() - 12))).c_str()); }
            else if (c == "p" || c == "print") { h.m.be(h.now_); auto p = h.m.chances(h.m.next.data(), 1); vector<int> id(p.size()); for (size_t i = 0; i < id.size(); i++) id[i] = i; std::partial_sort(id.begin(), id.begin() + 8, id.end(), [&](int a, int b) { return p[a] > p[b]; }); for (int i = 0; i < 8; i++) printf("%5.1f%%  %s\n", p[id[i]] * 100, flat(h.m.text(id[i])).c_str()); }
            else if (c == "l" || c == "list") { auto ls = h.lines(); int a = 1, z = ls.size(); w >> a >> z; if (z < a) z = ls.size(); for (int i = std::max(a, 1); i <= std::min<int>(z, ls.size()); i++) { string s = h.m.text(h.now_, ls[i - 1].from, ls[i - 1].to); while (!s.empty() && s.back() == '\n') s.pop_back(); printf("%4d %c %s\n", i, ls[i - 1].read ? ' ' : '>', s.c_str()); } }
            else if (c == "b" || c == "break") { string r = rest(); if (r.rfind("unsure", 0) == 0) { h.unsure = r.size() > 7 ? std::stof(r.substr(7)) : 0.5f; printf("will stop when its best word is below %.0f%%\n", h.unsure * 100); } else if (r.size() > 2 && r[0] == '/' && r.back() == '/') { r = r.substr(1, r.size() - 2); h.breaks.push_back({r, std::regex(r)}); printf("breakpoint %zu at /%s/\n", h.breaks.size(), r.c_str()); } else puts("b /text/ or b unsure 0.4"); }
            else if (c == "set") { string k; double v = 0; if (!(w >> k >> v)) puts("set temp 0.8 or set seed 7"); else if (k == "temp" && v >= 0) h.temp = v; else if (k == "seed") h.dice.seed((unsigned) v); else puts("set temp 0.8 or set seed 7"); }
            else if (c == "say") { for (auto x : h.m.split(rest())) h.now_.push_back(x); h.m.be(h.now_); }
            else if (c == "del" || c == "edit") {
                int n = 0; w >> n; auto ls = h.lines(); if (n < 1 || n > (int) ls.size() || !ls[n - 1].read) { puts("that isn't a line it read, see l"); continue; } Line L = ls[n - 1]; Tokens x(h.now_.begin(), h.now_.begin() + L.from), put; if (c == "edit") put = h.m.split(rest() + "\n");
                x.insert(x.end(), put.begin(), put.end()); x.insert(x.end(), h.now_.begin() + L.to, h.now_.begin() + h.answer); h.now_ = x; h.answer = h.checked = x.size(); h.m.be(h.now_); printf("%s line %d, its answer starts again\n", c == "del" ? "took out" : "changed", n);
            }
            else if (c == "why") {
                auto ls = h.lines(); int a = ls.size(), z = 0; w >> a >> z; if (!z) z = a; if (a < 1 || z > (int) ls.size() || a > z || ls[a - 1].read) { puts("nothing it wrote there yet"); continue; } int from = ls[a - 1].from, to = ls[z - 1].to; if (llama_vocab_is_eog(h.m.vocab, h.now_[to - 1])) to--; if (to <= from) { puts("nothing it wrote there yet"); continue; }
                printf("why did it write: %s\n", cut(flat(h.m.text(h.now_, from, to)), 160).c_str()); double t0 = now(); long r0 = h.m.read; auto y = h.why(from, to); for (size_t i = 0; i < std::min<size_t>(3, y.lines.size()); i++) if (y.lines[i].drop > 0.5 || !i) { auto & L = ls[y.lines[i].line]; printf("  line %d: without it, %s less likely | %s\n", y.lines[i].line + 1, times(y.lines[i].drop).c_str(), cut(flat(h.m.text(h.now_, L.from, L.to - 1)), 130).c_str()); }
                if (!y.lines.empty()) printf("  without line %d it writes: %s\n", y.lines[0].line + 1, cut(flat(y.instead), 160).c_str()); printf("  %d tries, %ld tokens read, %.1f s\n", y.tries, h.m.read - r0, now() - t0); h.m.be(h.now_);
            }
            else if (c == "futures") {
                int n = 20; w >> n; n = std::clamp(n, 1, 1000); w.clear(); string r = rest(), pat; vector<float> at; if (!r.empty() && r[0] == '/') { size_t e = r.rfind('/'); if (e > 0) { pat = r.substr(1, e - 1); r = r.substr(e + 1); } } std::istringstream q(r); string word; while (q >> word) if (word != "at") at.push_back(std::stof(word)); if (at.empty()) at.push_back(h.temp > 0 ? h.temp : 1);
                string had = h.m.text(h.now_, h.answer); for (float x : at) { double t0 = now(); auto all = h.futures(x > 0 ? n : 1, x, 120); std::map<string, int> kinds; int hit = 0; std::regex re(pat); for (auto & s : all) { if (!pat.empty()) hit += std::regex_search(had + s, re); kinds[cut(flat(s), 90)]++; } vector<std::pair<int, string>> top; for (auto & [s, k] : kinds) top.push_back({k, s}); std::sort(top.rbegin(), top.rend());
                    if (!pat.empty()) printf("temp %.2f: %d of %zu futures write /%s/ (%.1f s)\n", x, hit, all.size(), pat.c_str(), now() - t0); else { printf("temp %.2f: %zu futures, %zu different (%.1f s)\n", x, all.size(), kinds.size(), now() - t0); for (size_t i = 0; i < std::min<size_t>(5, top.size()); i++) printf("  %3d x %s\n", top[i].first, top[i].second.c_str()); } }
            }
            else puts("type help");
        } catch (const std::exception & e) { printf("didn't understand that: %s\n", e.what()); }
    }
}
