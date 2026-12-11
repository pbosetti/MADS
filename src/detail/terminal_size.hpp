/*
Size of the terminal attached to stdout, for the CLI tools that lay out text
by it (the broker dashboard, the bare `mads` subcommand list).

Author(s): Paolo Bosetti
*/
#ifndef MADS_DETAIL_TERMINAL_SIZE_HPP
#define MADS_DETAIL_TERMINAL_SIZE_HPP

#include <cstddef>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace Mads::detail {

/// Visible columns and rows of stdout's terminal; 80x24 when stdout is not
/// a terminal (piped, redirected) or the size cannot be read.
inline void terminal_size(std::size_t &width, std::size_t &height) {
  width = 80;
  height = 24;
#ifdef _WIN32
  CONSOLE_SCREEN_BUFFER_INFO info;
  if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) {
    width = info.srWindow.Right - info.srWindow.Left + 1;
    height = info.srWindow.Bottom - info.srWindow.Top + 1;
  }
#else
  struct winsize ws;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 &&
      ws.ws_row > 0) {
    width = ws.ws_col;
    height = ws.ws_row;
  }
#endif
}

} // namespace Mads::detail

#endif // MADS_DETAIL_TERMINAL_SIZE_HPP
