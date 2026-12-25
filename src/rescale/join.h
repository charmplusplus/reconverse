// The meeting of a running job with processes started later (+rescale_contact,
// +rescale_join). See doc/internals/rescale.md, "Processes that join".
#ifndef RECONVERSE_RESCALE_JOIN_H
#define RECONVERSE_RESCALE_JOIN_H

#include <string>
#include <vector>

namespace rescale_join {

// What process 0 tells a process that joins.
struct Plan {
  int node = -1;      // its number
  int numNodes = 0;   // the number of processes with it
  int kept = 0;       // of which this many were there before
  int pass = 0;       // the survivor pass about to start
  long counters[3] = {0, 0, 0}; // PE, node and list reduction ids handed out
};

// Process 0: opens a listening socket and writes its address to file.
void listen(const char *file, int handlers, size_t addrBytes);
bool listening();
// Process 0: takes in the processes that have connected since the last call and
// drops those that have gone. Returns how many wait.
int poll();
// Process 0: the network address of the i-th waiting process.
const std::vector<char> &address(int i);
// Process 0: sends the first n waiting processes their plan (plan.node is
// filled in) and the addresses of all processes, and forgets them.
void admit(int n, Plan plan, const std::vector<char> &table);
// Process 0, at exit: closes the socket and removes the file.
void close();

// A process that joins: connects to the job whose address is in file.
void connect(const char *file, int handlers, const std::vector<char> &addr);
// 1 when the plan has arrived, 0 when it has not, -1 when the job has ended
// or refused this process (why says which).
int pollPlan(Plan *plan, std::vector<char> *table, std::string *why);

} // namespace rescale_join
#endif
