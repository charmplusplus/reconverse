// The connection of process 0 of the job, and of a process that is to join it,
// to charm_coordinator (coord_client.h). See doc/internals/rescale.md,
// "Processes that join".
#ifndef RECONVERSE_RESCALE_JOIN_H
#define RECONVERSE_RESCALE_JOIN_H

#include <string>
#include <vector>

namespace rescale_join {

// Process 0 of the job at its start: connects to the coordinator at
// "host:port" and registers. handlers is the number of handlers the start
// function registered, identity the build (CmiRescaleSetIdentity), one item a
// line, addr this process's network address, arguments the job's command line,
// for the processes that join.
void registerJob(const std::string &where, int handlers,
                 const std::string &identity,
                 const std::vector<char> &addr, const std::string &arguments);
// The rest is for process 0 until the next comment.
// How many processes wait to join; 0 without a coordinator.
int poll();
// The network address of the i-th that waited at the last poll().
std::vector<char> address(int i);
// Lets the first joining of the last poll() into the job, as the last of its
// numNodes processes, whose network addresses are in table. Aborts if one has
// gone.
void commit(int numNodes, const std::vector<char> &table, int joining);

// A process that joins, before Converse starts: connects to the coordinator at
// "host:port", waits until the job has registered and gets its arguments. False
// if it cannot join (why says the reason).
bool jobArguments(const std::string &where, std::string *arguments,
                  std::string *why);
// Then registers it. False if it cannot join.
bool registerNewcomer(int handlers, const std::string &identity,
                      const std::vector<char> &addr, std::string *why);
// 1 when a rescale has taken this process in, as node of numNodes whose
// network addresses are in table; 0 when not yet; -1 when the job has ended.
int pollAdmitted(int *node, int *numNodes, std::vector<char> *table);

// In CmiAbort: sends the reason to the processes of the job that other launches
// started, which end too. Does nothing in a process without such a
// connection, or that ends because of such a message. Does not wait.
void reportAbort(int pe, const char *text);

// At exit, and when a rescale removes this process.
void close();

} // namespace rescale_join
#endif
