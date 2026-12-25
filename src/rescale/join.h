// The connection of a process of the job, and of one that is to join it, to
// charm_coordinator (coord_client.h). See doc/internals/rescale.md, "Processes
// that join".
#ifndef RECONVERSE_RESCALE_JOIN_H
#define RECONVERSE_RESCALE_JOIN_H

#include <string>
#include <vector>

namespace rescale_join {

// Every process of the job at its start: connects to the coordinator at
// "host:port" and registers. Returns when all have. handlers is the number of
// handlers the start function registered, addr this process's network address.
void registerMember(const std::string &where, int handlers,
                    const std::vector<char> &addr);
bool connected();
// Process 0: asks how many processes wait to join; 0 without a coordinator.
int poll();
// Process 0: the network address of the i-th that waited at the last poll().
std::vector<char> address(int i);
// Process 0: tells the coordinator that the processes in leaving have left and
// that the first joining of the last poll() are in the job now.
void commit(const std::vector<int> &leaving, int joining);

// A process that joins: registers with the coordinator of the job. False if
// it cannot join (why says the reason).
bool registerNewcomer(const std::string &where, int handlers,
                      const std::vector<char> &addr, std::string *why);
// 1 when a rescale has taken this process in, as node of numNodes whose
// network addresses are in table; 0 when not yet; -1 when the job has ended.
int pollAdmitted(int *node, int *numNodes, std::vector<char> *table);

// At exit.
void close();

} // namespace rescale_join
#endif
