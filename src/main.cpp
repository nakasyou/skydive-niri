#include "application.hpp"
#include "desktop/sdn.h"
#include <csignal>
#include <sys/stat.h>
#include <iostream>
int main(int argc, char **argv) {
  umask(0077);
  signal(SIGPIPE, SIG_IGN);
  signal(SIGINT, [](int) { interrupted = 1; });
  signal(SIGTERM, [](int) { interrupted = 1; });
  try {
    return application(argc, argv);
  } catch (const std::exception &e) {
    if (interrupted)
      return 0;
    std::cerr << "Fatal: " << e.what() << '\n';
    return 1;
  }
}
