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
    m.rewind(0); m.snaps.clear(); m.be(t); m.park(); m.be(other); m.unpark(true); m.be(t); Tokens u = t; u.push_back(t[5]); m.be(u); auto parked = m.next; m.rewind(0); m.snaps.clear(); m.be(t); m.be(u); must("parked and back, one token on", gap(parked, m.next), 0); return bad;
}
