// The neighbor graphs of the neighborhood seed balancer, for the seed it uses:
// each is regular, symmetric, without self-loops or double edges, and
// connected (seeds cannot leave the component they are created in).
#include "cldb_regular_graph.h"
#include <cstdio>

static int reached(const RegularGraph &g) {
  std::vector<char> seen(g.N(), 0);
  std::vector<int> todo{0};
  seen[0] = 1;
  int count = 0;
  while (!todo.empty()) {
    int v = todo.back();
    todo.pop_back();
    ++count;
    for (int u : g.neighbors(v))
      if (!seen[u]) {
        seen[u] = 1;
        todo.push_back(u);
      }
  }
  return count;
}

int main() {
  int bad = 0, graphs = 0;
  for (int C : {4, 6, 8, 16, 64}) {
    std::vector<int> sizes{1000, 4096, 32768};
    for (int N = C + 2; N <= 300; ++N) sizes.push_back(N);
    for (int N : sizes) {
      RegularGraph g(N, C, CLD_GRAPH_SEED);
      ++graphs;
      if (!g.verify() || reached(g) != N) {
        printf("seed_graph: bad graph for %d PEs, %d neighbors\n", N, C);
        ++bad;
      }
    }
  }
  printf("seed_graph: %d graphs, %d bad\n", graphs, bad);
  return bad != 0;
}
