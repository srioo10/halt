#define main halt_main
#include "../halt.cpp"
#undef main
// Going back must give exactly the memory it had. usage: exact MODEL PROMPT
int main(int, char ** v) {
    int bad = 0; auto must = [&](const char * what, double gap, double most) { printf("%-34s %.4f %s\n", what, gap, gap <= most ? "ok" : "TOO FAR"); bad += gap > most; };
    std::ifstream f(v[2]); std::stringstream b; b << f.rdbuf(); Halt h(v[1], 4096, 2); Mind & m = h.m; Tokens t = m.split(b.str()); int n = t.size();
    auto gap = [&](const vector<float> & a, const vector<float> & c) { double x = 0; auto p = m.chances(a.data(), 1), q = m.chances(c.data(), 1); for (size_t i = 0; i < p.size(); i++) x = std::max(x, (double) std::fabs(p[i] - q[i])); return x; };
    m.be(t); auto once = m.next; m.rewind(0); m.snaps.clear(); m.be(t); must("read twice the same way", gap(once, m.next), 0);
    m.rewind(0); m.snaps.clear(); m.stops = {33, 70, n - 20}; m.be(t); auto pieces = m.next; m.stops.clear(); must("read in other pieces (rounding)", gap(once, pieces), 0.1);
    Tokens other(t.begin(), t.begin() + n / 2); auto extra = m.split("Something else entirely.\nAnd more.\n"); other.insert(other.end(), extra.begin(), extra.end());
    m.rewind(0); m.snaps.clear(); m.be(t); m.be(other); m.be(t); auto back = m.next; must("after a detour and a rewind", gap(once, back), 0);
    m.rewind(0); m.snaps.clear(); m.be(t); m.park(); m.be(other); m.unpark(true); m.be(t); Tokens u = t; u.push_back(t[5]); m.be(u); auto parked = m.next; m.rewind(0); m.snaps.clear(); m.be(t); m.be(u); must("parked and back, one token on", gap(parked, m.next), 0);
    // several texts read side by side have to score like each of them read alone
    vector<Tokens> many; for (int cutout : {40, 90, 140}) { Tokens x(t.begin(), t.begin() + cutout); x.insert(x.end(), t.begin() + cutout + 15, t.end()); many.push_back(x); } many.push_back(t); int len = 12; double far = 0, turned = 0;
    m.rewind(0); m.snaps.clear(); auto got = m.side_by_side(many, len);
    for (size_t i = 0; i < many.size(); i++) { vector<double> e; Tokens best; m.rewind(0); m.snaps.clear(); m.be(many[i], many[i].size() - len, &e, &best); if (e.size() != got[i].each.size()) { far = 99; break; } for (size_t k = 0; k < e.size(); k++) { far = std::max(far, std::fabs(std::exp(e[k]) - std::exp(got[i].each[k]))); if (best[k] != got[i].best[k]) { m.be(Tokens(many[i].begin(), many[i].end() - len + k)); auto p = m.chances(m.next.data(), 1); turned = std::max(turned, (double) std::fabs(p[best[k]] - p[got[i].best[k]])); } } }
    must("side by side or one by one", far, 0.1);
    // Two words that are almost a tie swap places from rounding alone, in any model. A swap between words that are further apart than the rounding is a real mistake, even one.
    must("other first choice, how far apart", turned, 0.1); return bad;
}
