// Minimal unit-test helpers. Each tests/test_*.cpp is its own binary, run by
// `make test` from the booksim2 root.

#ifndef _TEST_UTIL_HPP_
#define _TEST_UTIL_HPP_

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "booksim.hpp"
#include "booksim_config.hpp"
#include "booksim_init.hpp"
#include "network.hpp"
#include "pcinet_build.hpp"   // QuietCout, BuildPcinet

static int g_test_failures = 0;
static int g_test_checks = 0;

#define CHECK(cond) do {                                                    \
    ++g_test_checks;                                                        \
    if(!(cond)) {                                                           \
      ++g_test_failures;                                                    \
      std::cout << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond     \
                << std::endl;                                               \
    }                                                                       \
  } while(0)

#define CHECK_EQ(a, b) do {                                                 \
    ++g_test_checks;                                                        \
    if(!((a) == (b))) {                                                     \
      ++g_test_failures;                                                    \
      std::cout << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #a " == " \
                #b " (" << (a) << " vs " << (b) << ")" << std::endl;        \
    }                                                                       \
  } while(0)

static inline int TestSummary(const char * name) {
  std::cout << name << ": " << g_test_checks << " checks, " << g_test_failures
            << " failures" << std::endl;
  return g_test_failures ? 1 : 0;
}

// Parses a config file and applies key=value overrides, as Engine::Create does.
static inline void LoadConfig(BookSimConfig & config, const std::string & file,
                              const std::vector<std::pair<std::string, std::string> > & ov) {
  config.ParseFile(file);
  for(size_t i = 0; i < ov.size(); ++i) {
    std::ostringstream os;
    os << ov[i].first << " = " << ov[i].second;
    config.ParseString(os.str());
  }
}

// Creates /tmp/<prefix>_XXXXXX holding `text` and returns its path; the caller
// removes it. Counts one check.
static inline std::string WriteTempFile(const std::string & prefix, const std::string & text) {
  std::string path = "/tmp/" + prefix + "_XXXXXX";
  int fd = mkstemp(&path[0]);
  CHECK(fd >= 0);
  close(fd);
  std::ofstream f(path.c_str());
  f << text;
  return path;
}

// A child process whose stdout the parent reads. BookSim reports a
// configuration error by ending the process, so a test that expects one makes
// the failing call in a child. `out` holds what the child printed, after Wait().
class ChildCapture {
  pid_t _pid;
  int _fd;
public:
  std::string out;
  ChildCapture() : _pid(-1), _fd(-1) {}
  // Forks; false if the pipe cannot be made. `with_stderr` sends the child's
  // stderr down the pipe as well.
  bool Start(bool with_stderr = false) {
    int fds[2];
    if(pipe(fds) != 0) return false;
    _pid = fork();
    if(_pid == 0) {
      dup2(fds[1], 1);
      if(with_stderr) dup2(fds[1], 2);
      close(fds[0]);
      return true;
    }
    close(fds[1]);
    _fd = fds[0];
    return true;
  }
  bool InChild() const { return _pid == 0; }
  // In the parent: reads the child's output, reaps it and returns its wait status.
  int Wait() {
    char buf[512];
    ssize_t n;
    while((n = read(_fd, buf, sizeof(buf))) > 0) out.append(buf, n);
    close(_fd);
    int status = 0;
    waitpid(_pid, &status, 0);
    return status;
  }
};

#endif
