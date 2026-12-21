/*
 * td_nn_io.h - included before third_party/bnn/nn.c (-include): the
 * library's progress lines and error messages (printf, fprintf, perror)
 * go to td_nn_note() (td_py_nn.c) instead of the process's stdout and
 * stderr, which on a PC are the terminal the desktop draws on. The nn
 * module raises the last error message when a call fails.
 */
#ifndef TD_NN_IO_H
#define TD_NN_IO_H

#include <errno.h>
#include <stdio.h>
#include <string.h>

void td_nn_note(int error, const char *fmt, ...);

#define printf(...)          td_nn_note(0, __VA_ARGS__)
#define fprintf(stream, ...) td_nn_note((stream) == stderr, __VA_ARGS__)
#define perror(what)         td_nn_note(1, "%s: %s", (what), strerror(errno))

#endif /* TD_NN_IO_H */
