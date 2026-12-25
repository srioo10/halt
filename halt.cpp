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
#include <set>
#include <random>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
using std::string; using std::vector;
using Tokens = vector<llama_token>;

static double now() { return ggml_time_us() / 1e6; }
[[noreturn]] static void die(const string & why) { fprintf(stderr, "halt: %s\n", why.c_str()); exit(1); }
struct Trouble : std::runtime_error { using std::runtime_error::runtime_error; };          // it can't do that, but the session goes on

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
        Tokens t(s.size() + 8); int n = llama_tokenize(vocab, s.data(), s.size(), t.data(), t.size(), false, true); if (n < 0) throw Trouble("can't split this text into tokens"); t.resize(n); return t;
    }
    string text(llama_token t) const { char b[256]; int n = llama_token_to_piece(vocab, t, b, sizeof b, 0, true); return string(b, std::max(n, 0)); }
    string text(const Tokens & t, int from = 0, int to = -1) const { string s; for (int i = from; i < (to < 0 ? (int) t.size() : to); i++) s += text(t[i]); return s; }
    bool special(llama_token t) const { return llama_vocab_is_control(vocab, t) || llama_vocab_is_eog(vocab, t); }

    bool fits(size_t n) const { return (int) n <= room - 8; }
    // The engine gave up halfway, so what is in memory is unknown. Drop it all: the next command reads the text again.
    [[noreturn]] void lost(const string & why) { llama_memory_clear(mem, true); llama_batch_ext_clear(batch); seen.clear(); snaps.clear(); stops.clear(); parked = {}; throw Trouble(why); }
    void put(int seq, int pos, llama_token t, bool score) {
        int i = llama_batch_ext_add_token(batch, seq, t); llama_pos p = pos; if (i < 0 || !llama_batch_ext_set_pos(batch, i, &p) || !llama_batch_ext_set_output_logits(batch, i, score)) lost("the engine refused a token");
    }
    void go() { if (int e = llama_process(ctx, LLAMA_PROCESS_TYPE_DECODE, batch)) lost(e == 1 ? "there is no room left for that, go back or start with a larger -c" : "the engine failed to read"); }

    void snap() {
        if (rewinds || snaps.count(seen.size())) return;
        vector<uint8_t> d(llama_state_seq_get_size_ext(ctx, 0, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY)); if (llama_state_seq_get_data_ext(ctx, d.data(), d.size(), 0, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY) != d.size()) lost("couldn't save the model's memory");
        snaps[seen.size()] = std::move(d);
        if (snaps.size() > KEEP) { int odd = 0; for (auto it = snaps.begin(); it != std::prev(snaps.end());) it = odd++ % 2 ? snaps.erase(it) : std::next(it); }
    }
    // Forget everything after the first n tokens, or a little more if the nearest snapshot is earlier.
    void rewind(int n) {
        if (n >= (int) seen.size()) return;
        snaps.erase(snaps.upper_bound(n), snaps.end());
        if (n && rewinds) { if (!llama_memory_seq_rm(mem, 0, n, -1)) lost("couldn't rewind"); }
        else if (n && !snaps.empty()) {
            auto & [at, d] = *snaps.rbegin(); n = at;
            if (llama_state_seq_set_data_ext(ctx, d.data(), d.size(), 0, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY) != d.size() || !llama_memory_seq_rm(mem, 0, n, -1)) lost("couldn't put the model's memory back");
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
    double be(const Tokens & want, int scored = -1, vector<double> * each = nullptr, Tokens * best = nullptr) {
        if (want.empty()) throw Trouble("there would be nothing left to read"); if (!fits(want.size())) throw Trouble("the text doesn't fit, start with a larger -c"); if (scored < 0) scored = want.size();
        int same = 0; while (same < (int) std::min(seen.size(), want.size()) && seen[same] == want[same]) same++;
        if (same == (int) want.size() && same == (int) seen.size() && scored >= same) return 0;
        rewind(std::max(0, std::min({same, (int) want.size() - 1, scored - 1}))); double sum = 0;
        while (seen.size() < want.size()) {
            int a = seen.size(), z = std::min<int>(want.size(), a + BATCH);
            if (!rewinds) for (int i = a + GAP; i < z; i++) if (text(want[i - 1]).find('\n') != string::npos) { z = i; break; }                            // stop at a line start to take a snapshot
            if (!rewinds) for (int i : stops) if (i > a && i < z) z = i;
            llama_batch_ext_clear(batch); for (int i = a; i < z; i++) put(0, i, want[i], i + 1 >= scored || i + 1 == (int) want.size()); go(); read += z - a;
            for (int i = std::max(a, scored - 1); i < z && i + 1 < (int) want.size(); i++) { const float * s = llama_get_logits_ith(ctx, i - a); double l = logp(s, want[i + 1]); sum += l; if (each) each->push_back(l); if (best) best->push_back(std::max_element(s, s + words) - s); }
            if (z == (int) want.size()) { const float * s = llama_get_logits_ith(ctx, z - a - 1); next.assign(s, s + words); }
            seen.insert(seen.end(), want.begin() + a, want.begin() + z); snap();
        }
        return sum;
    }

    // How likely each of these texts makes its own last `len` tokens. They're read side by side, which is a lot faster than one after the other. Memory ends up holding what they all start with.
    struct Told { double sum = 0; vector<double> each; Tokens best; };
    vector<Told> side_by_side(const vector<Tokens> & texts, int len) {
        vector<Told> out(texts.size()); size_t done = 0; if (texts.empty()) return out; int same = texts[0].size() - len - 1; for (auto & t : texts) { int k = 0; while (k < same && k < (int) t.size() - len - 1 && t[k] == texts[0][k]) k++; same = k; }
        if (same < 1) { for (size_t i = 0; i < texts.size(); i++) out[i].sum = be(texts[i], texts[i].size() - len, &out[i].each, &out[i].best); return out; }
        be(Tokens(texts[0].begin(), texts[0].begin() + same));
        while (done < texts.size()) {
            size_t n = 0; int load = 0; while (done + n < texts.size() && (int) n < FORKS - 1 && (!n || load + (int) texts[done + n].size() - same < std::min(room / 3, room - same - 8))) load += texts[done + n++].size() - same;
            struct At { int text, k; }; vector<At> scored; llama_batch_ext_clear(batch); int held = 0; auto flush = [&] { if (!held) return; go(); for (size_t i = 0; i < scored.size(); i++) if (scored[i].text >= 0) { auto & t = texts[done + scored[i].text]; auto & o = out[done + scored[i].text]; const float * l = llama_get_logits_ith(ctx, i); double p = logp(l, t[scored[i].k]); o.sum += p; o.each.push_back(p); o.best.push_back(std::max_element(l, l + words) - l); } llama_batch_ext_clear(batch); scored.clear(); held = 0; };
            for (size_t i = 0; i < n; i++) { llama_memory_seq_rm(mem, i + 1, -1, -1); llama_memory_seq_cp(mem, 0, i + 1, -1, -1); }
            for (size_t i = 0; i < n; i++) { auto & t = texts[done + i]; int z = t.size(); for (int k = same; k + 1 < z; k++) { if (held == BATCH) flush(); bool sc = k + 1 >= z - len; put(i + 1, k, t[k], sc); scored.push_back({sc ? (int) i : -1, k + 1}); held++; read++; } } flush();
            for (size_t i = 0; i < n; i++) llama_memory_seq_rm(mem, i + 1, -1, -1); done += n;
        }
        return out;
    }
};

// ---------- the debugger ----------

struct Line { int from, to; bool read; int no; };                           // tokens [from, to), whether the model read it (or wrote it), and its number in the file

struct Halt {
    Mind m; Tokens now_; int answer = 0;                                    // everything so far, and where the model's own words begin
    float temp = 0, unsure = 0; vector<std::pair<string, std::regex>> breaks; std::mt19937 dice{1};
    vector<int> hits; int held = -1;                                        // how long the text was at each breakpoint, and where it last stopped because it hesitated: going on has to get past these
    Halt(const string & path, int ctx, int threads) : m(path, ctx, threads) {}

    void load(const string & s) { start(m.split(s)); }
    void start(const Tokens & t) { m.be(t); now_ = t; answer = t.size(); hits.clear(); held = -1; }
    void back(int n) { if (!n) return; now_.resize(now_.size() - n); while (!hits.empty() && hits.back() > (int) now_.size()) hits.pop_back(); held = -1; m.be(now_); }
    bool over() const { return (int) now_.size() > answer && llama_vocab_is_eog(m.vocab, now_.back()); }
    vector<Line> lines() const {
        vector<Line> out; int a = 0, no = 1; for (int i = 0; i < (int) now_.size(); i++) if (i + 1 == (int) now_.size() || i + 1 == answer || m.text(now_[i]).find('\n') != string::npos) { out.push_back({a, i + 1, i < answer, no}); string s = m.text(now_, a, i + 1); no += std::count(s.begin(), s.end(), '\n'); a = i + 1; } return out;
    }
    llama_token pick(const float * s, float t, std::mt19937 & d) const {
        if (t <= 0) return std::max_element(s, s + m.words) - s; auto p = m.chances(s, t); double r = std::uniform_real_distribution<>(0, 1)(d); for (int i = 0; i < m.words; i++) if ((r -= p[i]) <= 0) return i; return std::max_element(p.begin(), p.end()) - p.begin();
    }
    // One token. Says why it stopped, or nothing.
    string step(bool heed = true) {
        if (over()) return "it has finished"; if (!m.fits(now_.size() + 1)) return "no room left after " + std::to_string(now_.size()) + " tokens, go back or start with a larger -c"; m.be(now_);
        if (heed && unsure > 0 && held != (int) now_.size()) { auto p = m.chances(m.next.data(), 1); float top = *std::max_element(p.begin(), p.end()); if (top < unsure) { held = now_.size(); char b[80]; snprintf(b, sizeof b, "it hesitates: its best word has a %.0f%% chance", top * 100); return b; } }
        now_.push_back(pick(m.next.data(), temp, dice)); held = -1; if (over()) return "it has finished";
        if (heed) { string s = m.text(now_, hits.empty() ? answer : hits.back()); for (auto & [name, re] : breaks) if (std::regex_search(s, re)) { hits.push_back(now_.size()); return "breakpoint /" + name + "/"; } }
        return "";
    }
    string go(int most, bool show) {
        for (int i = 0; i < most; i++) { size_t had = now_.size(); string why = step(); if (show && now_.size() > had && !over()) { fputs(m.text(now_.back()).c_str(), stdout); fflush(stdout); } if (!why.empty()) return why; } return "that's " + std::to_string(most) + " tokens";
    }

    struct Cause { int line; double head, drop; int turn; }; struct Why { vector<Cause> lines; double all = 0; int tries = 0; string instead, choice; vector<int> either; bool sure = false; };
    Tokens without(const vector<Line> & ls, const vector<int> & gone, int upto) const {
        Tokens t; size_t g = 0; for (int i = 0; i < (int) ls.size() && ls[i].from < upto; i++) { if (g < gone.size() && gone[g] == i) { g++; continue; } t.insert(t.end(), now_.begin() + ls[i].from, now_.begin() + std::min(ls[i].to, upto)); } return t;
    }
    // Which line it read made it write tokens [from, to)? There are two answers. One line makes it choose this way: without it, it takes another turn at the word where the choice is made.
    // Another line may only lend the words: without that one it does the same thing, written differently.
    using Told = Mind::Told;
    Why why(int from, int to) {
        Why w; auto ls = lines(); vector<int> all; Tokens target(now_.begin() + from, now_.begin() + to); int len = target.size();
        int opening = answer; while (opening > 0 && !m.special(now_[opening - 1])) opening--;                       // the chat format's own start of the answer isn't something it read
        for (int i = 0; i < (int) ls.size(); i++) { bool plain = ls[i].read && ls[i].to <= opening && !m.text(now_, ls[i].from, ls[i].to - 1).empty(); for (int k = ls[i].from; k < ls[i].to; k++) plain = plain && !m.special(now_[k]); if (plain) all.push_back(i); }
        auto told = [&](const vector<int> & gone) { Tokens x = without(ls, gone, from); int at = x.size(); x.insert(x.end(), target.begin(), target.end()); w.tries++; if (!all.empty()) m.stops = {ls[all[0]].from, at}; Told t; t.sum = m.be(x, at, &t.each, &t.best); m.stops.clear(); return t; };
        Told base = told({}); if (all.empty() || (int) base.each.size() != len) return w; m.park();
        auto alone = [&](const vector<vector<int>> & keeps, int n) { vector<Tokens> texts; for (auto & kept : keeps) { vector<int> gone; for (int l : all) if (!std::count(kept.begin(), kept.end(), l)) gone.push_back(l); Tokens x = without(ls, gone, from); x.insert(x.end(), target.begin(), target.begin() + n); texts.push_back(x); } w.tries += texts.size(); return m.side_by_side(texts, n); };
        auto cut = [&](const vector<int> & gone) { m.unpark(); return told(gone); };
        auto turns = [&](const Told & t) { for (int k = 0; k < len; k++) if (t.best[k] != target[k] && base.each[k] - t.each[k] > 0.5) return k; return len; };      // the first word where it goes another way
        auto parts = [](const vector<int> & v, int n) { vector<vector<int>> out; n = std::min<int>(n, v.size()); for (int i = 0; i < n; i++) out.push_back({v.begin() + v.size() * i / n, v.begin() + v.size() * (i + 1) / n}); return out; };
        // Without all it read, where would it have gone another way first? That's the word where the choice is made.
        auto pieces = parts(all, 6); auto first = pieces; first.push_back({}); auto t1 = alone(first, len); Told none = t1.back(); w.all = base.sum - none.sum; int choice = std::min(turns(none), len - 1); auto head = [&](const Told & t) { double d = 0; for (int k = 0; k <= choice; k++) d += t.each[k]; return d; };
        // Suspects are cheap to find: show it one part of the text at a time, then one line at a time, and see which one alone makes it choose this, and which one alone gives it the words.
        struct Sus { double head, sum; int l; }; vector<Sus> found, one; for (size_t i = 0; i < pieces.size(); i++) found.push_back({head(t1[i]), t1[i].sum, (int) i});
        auto by_head = [](const Sus & a, const Sus & b) { return a.head > b.head; }; auto by_sum = [](const Sus & a, const Sus & b) { return a.sum > b.sum; };
        std::sort(found.begin(), found.end(), by_sum); auto single = [](const vector<int> & v) { vector<vector<int>> out; for (int l : v) out.push_back({l}); return out; }; auto & worded = pieces[found[0].l]; auto t2 = alone(single(worded), len);
        size_t wordy = 0; for (size_t i = 0; i < worded.size(); i++) { one.push_back({head(t2[i]), t2[i].sum, worded[i]}); if (t2[i].sum > t2[wordy].sum) wordy = i; }
        std::sort(found.begin(), found.end(), by_head); vector<int> more; for (size_t i = 0; i < found.size() && i < 2; i++) if ((!i || found[i].head > found[0].head - 1.5) && &pieces[found[i].l] != &worded) for (int l : pieces[found[i].l]) more.push_back(l);
        auto t3 = alone(single(more), choice + 1); for (size_t i = 0; i < more.size(); i++) one.push_back({head(t3[i]), 0, more[i]});          // these only have to be read up to the choice
        vector<int> suspects; auto add = [&](int l) { if (!std::count(suspects.begin(), suspects.end(), l)) suspects.push_back(l); };
        std::sort(one.begin(), one.end(), by_head); for (size_t i = 0; i < one.size() && i < 2; i++) add(one[i].l); add(worded[wordy]);
        // The proof isn't: take a suspect out of the whole text and read what follows it again.
        std::map<int, Cause> seen; auto keep = [&](int l, const Told & t) { seen[l] = {l, head(base) - head(t), base.sum - t.sum, turns(t)}; }; auto decides = [&](const Cause & c) { return c.turn <= choice; };
        for (size_t i = 0; i < suspects.size(); i++) { bool last = i + 1 == suspects.size(); if (!last && i && decides(seen[suspects[0]])) continue; keep(suspects[i], cut({suspects[i]})); }          // once a line is proven to decide, only the one with the words is left to look at
        auto found_it = [&] { for (auto & [_, c] : seen) if (decides(c)) return true; return false; };
        if (!found_it() && suspects.size() > 1) { vector<int> two = {one[0].l, one[1].l}; std::sort(two.begin(), two.end()); if (turns(cut(two)) <= choice) w.either = two; }      // each of the two is enough
        if (!found_it() && w.either.empty()) {                                                         // no suspect explains it: take out everything, part by part, and go into the parts that matter
            std::function<void(vector<int>, int)> look = [&](vector<int> part, int deep) {
                vector<std::pair<double, vector<int>>> hit; for (auto & x : parts(part, 6)) { if (x.size() == 1 && seen.count(x[0])) continue; auto t = cut(x); hit.push_back({(turns(t) <= choice ? 100 : 0) + head(base) - head(t), x}); if (x.size() == 1) keep(x[0], t); }
                std::sort(hit.begin(), hit.end(), [](auto & a, auto & b) { return a.first > b.first; }); if (!hit.empty() && hit[0].second.size() > 1 && deep < 3 && hit[0].first > 0.5) look(hit[0].second, deep + 1);
            }; look(all, 0);
        }
        m.unpark(true); for (auto & [_, c] : seen) w.lines.push_back(c);
        std::sort(w.lines.begin(), w.lines.end(), [&](auto & a, auto & b) { bool x = decides(a), y = decides(b); return x != y ? x : x ? a.head > b.head : a.drop > b.drop; });
        if (!w.either.empty()) std::stable_sort(w.lines.begin(), w.lines.end(), [&](auto & a, auto & b) { return std::count(w.either.begin(), w.either.end(), a.line) > std::count(w.either.begin(), w.either.end(), b.line); });
        w.choice = m.text(target, choice, choice + 1); w.sure = found_it(); if (!w.lines.empty()) w.instead = instead(w.either.empty() ? vector<int>{w.lines[0].line} : w.either, from, 40); return w;
    }
    // What it would write from token `from` if it had never read these lines.
    string instead(const vector<int> & gone, int from, int most) {
        Tokens x = without(lines(), gone, from); string out; int at = x.size(); for (int i = 0; i < most && m.fits(x.size()); i++) { m.be(x); x.push_back(pick(m.next.data(), 0, dice)); if (llama_vocab_is_eog(m.vocab, x.back())) { x.pop_back(); break; } if (m.text(x.back()).find('\n') != string::npos) break; } out = m.text(x, at); return out;
    }
    // Play this moment n times. Returns what each future wrote.
    vector<string> futures(int n, float t, int most) {
        vector<string> out; m.be(now_); int most_at_once = (m.room - (int) now_.size()) / most; if (most_at_once < 1) throw Trouble("no room left to play futures of " + std::to_string(most) + " tokens, go back or start with a larger -c");
        while ((int) out.size() < n) {
            int k = std::min<int>({Mind::FORKS, most_at_once, n - (int) out.size()}), left = k; vector<string> s(k); vector<vector<float>> p(k, m.next); vector<bool> done(k); vector<int> row(k);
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
    string model, file; int ctx = 8192, threads = 6; for (int i = 1; i < argc; i++) { string a = argv[i]; if (a == "-h" || a == "--help") { printf("halt -m model.gguf [-c context] [-t threads] prompt.txt\n\nThen, at (halt):\n%s", HELP); return 0; } else if (a == "-m" && i + 1 < argc) model = argv[++i]; else if (a == "-c" && i + 1 < argc) ctx = atoi(argv[++i]); else if (a == "-t" && i + 1 < argc) threads = atoi(argv[++i]); else file = a; }
    if (model.empty() || file.empty()) die("usage: halt -m model.gguf [-c context] [-t threads] prompt.txt"); std::ifstream f(file); if (!f) die("can't read " + file); std::stringstream b; b << f.rdbuf();
    Halt h(model, ctx, threads); double t = now(); try { h.load(b.str()); } catch (const Trouble & e) { die(e.what()); } printf("read %zu tokens in %.1f s. type help\n", h.now_.size(), now() - t);
    for (string in; printf("(halt) "), fflush(stdout), std::getline(std::cin, in);) {
        std::istringstream w(in); string c; w >> c; auto rest = [&] { string r; std::getline(w >> std::ws, r); return r; }; auto stop = [&](const string & why) { printf("\n[%s]\n", why.c_str()); };
        try {
            if (c.empty()) continue; else if (c == "q" || c == "quit") break; else if (c == "help" || c == "h") fputs(HELP, stdout);
            else if (c == "run" || c == "c" || c == "continue") stop(h.go(2000, true));
            else if (c == "s" || c == "step") { int n = 1; w >> n; stop(h.go(std::max(n, 1), true)); }
            else if (c == "n" || c == "next") { string why; while (why.empty()) { size_t had = h.now_.size(); why = h.step(); if (h.now_.size() > had && !h.over()) { string s = h.m.text(h.now_.back()); fputs(s.c_str(), stdout); if (why.empty() && s.find('\n') != string::npos) why = "end of the line"; } } stop(why); }
            else if (c == "back") { int n = 1; w >> n; n = std::clamp<int>(n, 0, h.now_.size() - h.answer); h.back(n); printf("took back %d, it now ends with: %s\n", n, flat(h.m.text(h.now_, std::max<int>(0, h.now_.size() - 12))).c_str()); }
            else if (c == "p" || c == "print") { h.m.be(h.now_); auto p = h.m.chances(h.m.next.data(), 1); vector<int> id(p.size()); for (size_t i = 0; i < id.size(); i++) id[i] = i; std::partial_sort(id.begin(), id.begin() + 8, id.end(), [&](int a, int b) { return p[a] > p[b]; }); for (int i = 0; i < 8; i++) printf("%5.1f%%  %s\n", p[id[i]] * 100, flat(h.m.text(id[i])).c_str()); }
            else if (c == "l" || c == "list") { auto ls = h.lines(); int a = 1, z = 0; w >> a >> z; for (auto & L : ls) if (L.no >= a && (z < a || L.no <= z)) { string s = h.m.text(h.now_, L.from, L.to); while (!s.empty() && s.back() == '\n') s.pop_back(); printf("%4d %c %s\n", L.no, L.read ? ' ' : '>', s.c_str()); } }
            else if (c == "b" || c == "break") { string r = rest(); if (r.rfind("unsure", 0) == 0) { h.unsure = r.size() > 7 ? std::stof(r.substr(7)) : 0.5f; printf("will stop when its best word is below %.0f%%\n", h.unsure * 100); } else if (r.size() > 2 && r[0] == '/' && r.back() == '/') { r = r.substr(1, r.size() - 2); h.breaks.push_back({r, std::regex(r)}); printf("breakpoint %zu at /%s/\n", h.breaks.size(), r.c_str()); } else puts("b /text/ or b unsure 0.4"); }
            else if (c == "set") { string k; double v = 0; if (!(w >> k >> v)) puts("set temp 0.8 or set seed 7"); else if (k == "temp" && v >= 0) h.temp = v; else if (k == "seed") h.dice.seed((unsigned) v); else puts("set temp 0.8 or set seed 7"); }
            else if (c == "say") { Tokens x = h.now_; for (auto t : h.m.split(rest())) x.push_back(t); h.m.be(x); h.now_ = x; }
            else if (c == "del" || c == "edit") {
                int n = 0; w >> n; auto ls = h.lines(); auto at = std::find_if(ls.begin(), ls.end(), [&](auto & L) { return L.read && L.no == n; }); if (at == ls.end()) { puts("that isn't a line it read, see l"); continue; } Line L = *at; Tokens x(h.now_.begin(), h.now_.begin() + L.from), put;
                if (c == "edit") { string old = h.m.text(h.now_, L.from, L.to); put = h.m.split(rest() + old.substr(old.find_last_not_of('\n') + 1)); }          // it keeps the empty lines after it
                x.insert(x.end(), put.begin(), put.end()); x.insert(x.end(), h.now_.begin() + L.to, h.now_.begin() + h.answer); h.start(x); printf("%s line %d, its answer starts again\n", c == "del" ? "took out" : "changed", n);
            }
            else if (c == "why") {
                auto ls = h.lines(); int a = ls.back().no, z = 0; w >> a >> z; if (!z) z = a; int from = -1, to = -1; for (auto & L : ls) if (!L.read && L.no >= a && L.no <= z) { if (from < 0) from = L.from; to = L.to; } if (from < 0) { puts("nothing it wrote there yet"); continue; } if (llama_vocab_is_eog(h.m.vocab, h.now_[to - 1])) to--; if (to <= from) { puts("nothing it wrote there yet"); continue; }
                printf("why did it write: %s\n", cut(flat(h.m.text(h.now_, from, to)), 160).c_str()); double t0 = now(); long r0 = h.m.read; auto y = h.why(from, to); auto row = [&](const Halt::Cause & c, double by) { auto & L = ls[c.line]; printf("  line %d: without it, %s less likely | %s\n", L.no, times(by).c_str(), cut(flat(h.m.text(h.now_, L.from, L.to - 1)), 130).c_str()); };
                if (!y.lines.empty()) {
                    if (y.either.size() == 2) { puts("either of these is enough, it does the same with only one of them:"); for (auto & c : y.lines) if (std::count(y.either.begin(), y.either.end(), c.line)) row(c, c.head); printf("  without both it writes: %s\n", cut(flat(y.instead), 160).c_str()); }
                    else {
                        printf(y.sure ? "it chose this way at \"%s\", because of\n" : "no single line decides this. The one that matters most at \"%s\" is\n", flat(y.choice).c_str()); row(y.lines[0], y.lines[0].head); printf("  without line %d it writes: %s\n", ls[y.lines[0].line].no, cut(flat(y.instead), 160).c_str());
                        auto words = std::max_element(y.lines.begin(), y.lines.end(), [](auto & a, auto & b) { return a.drop < b.drop; }); if (words != y.lines.begin() && words->drop > 2) { puts("it took the words from"); row(*words, words->drop); }
                    }
                }
                printf("  %d tries, %ld tokens read, %.1f s\n", y.tries, h.m.read - r0, now() - t0); h.m.be(h.now_);
            }
            else if (c == "futures") {
                int n = 20; w >> n; n = std::clamp(n, 1, 1000); w.clear(); string r = rest(), pat; vector<float> at; if (!r.empty() && r[0] == '/') { size_t e = r.rfind('/'); if (e > 0) { pat = r.substr(1, e - 1); r = r.substr(e + 1); } } std::istringstream q(r); string word; while (q >> word) if (word != "at") at.push_back(std::stof(word)); if (at.empty()) at.push_back(h.temp > 0 ? h.temp : 1);
                string had = h.m.text(h.now_, h.answer); for (float x : at) { double t0 = now(); auto all = h.futures(x > 0 ? n : 1, x, 120); std::map<string, int> kinds; int hit = 0; std::regex re(pat); for (auto & s : all) { if (!pat.empty()) hit += std::regex_search(had + s, re); kinds[cut(flat(s), 90)]++; } vector<std::pair<int, string>> top; for (auto & [s, k] : kinds) top.push_back({k, s}); std::sort(top.rbegin(), top.rend());
                    if (!pat.empty()) printf("temp %.2f: %d of %zu futures write /%s/ (%.1f s)\n", x, hit, all.size(), pat.c_str(), now() - t0); else { printf("temp %.2f: %zu futures, %zu different (%.1f s)\n", x, all.size(), kinds.size(), now() - t0); for (size_t i = 0; i < std::min<size_t>(5, top.size()); i++) printf("  %3d x %s\n", top[i].first, top[i].second.c_str()); } }
            }
            else puts("type help");
        } catch (const Trouble & e) { printf("can't do that: %s\n", e.what()); } catch (const std::exception & e) { printf("didn't understand that: %s\n", e.what()); }
    }
    return 0;
}
