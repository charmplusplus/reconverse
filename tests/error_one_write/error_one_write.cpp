// CmiError issues each message as one write, and so does CmiPrintf for one
// that fits in stdout's buffer. Standard error, and first standard output,
// are replaced by one end of a datagram socket pair, on which every write is
// one datagram; the other end then receives each message whole, or the test
// fails.
#include "converse.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

// CmiPrintf of a 600-byte line, with standard output a datagram socket
// before any use of stdout; null if it arrives as one write.
static const char *printfOneWrite(int sv[2]) {
  static char buf[8192];
  int saved = dup(STDOUT_FILENO);
  if (saved < 0 || dup2(sv[0], STDOUT_FILENO) < 0) return "dup2 of stdout";
  std::string body(599, 'p');
  CmiPrintf("%s\n", body.c_str());
  ssize_t n = recv(sv[1], buf, sizeof(buf), MSG_DONTWAIT);
  bool second = recv(sv[1], buf + 1000, 100, MSG_DONTWAIT) >= 0;
  dup2(saved, STDOUT_FILENO);
  close(saved);
  if (n != 600 || memcmp(buf, body.data(), 599) != 0 || buf[599] != '\n' ||
      second)
    return "CmiPrintf's 600-byte line did not arrive as one write";
  return nullptr;
}

int main() {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) {
    printf("error_one_write FAIL: socketpair\n");
    return 1;
  }
  if (const char *e = printfOneWrite(sv)) {
    printf("error_one_write FAIL: %s\n", e);
    return 1;
  }
  fflush(stderr);
  int saved = dup(STDERR_FILENO);
  if (saved < 0 || dup2(sv[0], STDERR_FILENO) < 0) {
    printf("error_one_write FAIL: dup2\n");
    return 1;
  }
  // Message lengths, newline included: within the 1024-byte stack buffer,
  // filling it, and the heap buffer. Under 2048 bytes, macOS's largest
  // datagram. Each is received before the next is written.
  const size_t sizes[] = {600, 1023, 1024, 1500};
  static char buf[8192];
  char err[160] = "";
  for (size_t want : sizes) {
    std::string body(want - 1, 'x');
    int ret = CmiError("%s\n", body.c_str());
    ssize_t n = recv(sv[1], buf, sizeof(buf), MSG_DONTWAIT);
    if (ret != (int)want)
      snprintf(err, sizeof(err), "CmiError returned %d for a %zu-byte "
               "message", ret, want);
    else if (n != (ssize_t)want)
      snprintf(err, sizeof(err), "a message of %zu bytes arrived as a write "
               "of %zd bytes", want, n);
    else if (memcmp(buf, body.data(), want - 1) != 0 || buf[want - 1] != '\n')
      snprintf(err, sizeof(err), "the %zu-byte message's bytes differ", want);
    else if (recv(sv[1], buf, sizeof(buf), MSG_DONTWAIT) >= 0)
      snprintf(err, sizeof(err), "a second write for the %zu-byte message",
               want);
    if (err[0] != '\0') break;
  }
  dup2(saved, STDERR_FILENO);
  close(saved);
  if (err[0] != '\0') {
    printf("error_one_write FAIL: %s\n", err);
    return 1;
  }
  printf("error_one_write PASS: CmiPrintf 600 bytes, CmiError 600, 1023, "
         "1024 and 1500 bytes, one write each\n");
  return 0;
}
