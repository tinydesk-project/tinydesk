# bnn in TinyDesk

[bnn](https://github.com/schikani/nn) by Shivang Chikani is a small neural-network
library in C (MIT, see [LICENSE](LICENSE)): dense, convolutional, pooling,
dropout and embedding layers; SGD, momentum and Adam; models saved as
`.bnn3` files. It depends only on libc and libm.

TinyDesk uses two of its files, unchanged:

| File | What it is |
|---|---|
| `nn.h` | the library's API |
| `nn.c` | the library |

The rest of bnn (dataset helpers, image loading, examples, tools) is not
needed here. Version: bnn 2.0.0, the convolutional library, as of
2026-12-20.

How TinyDesk builds it:

* `nn.c` is compiled into MicroPython's library (`CMakeLists.txt`,
  `ports/esp_idf/components/micropython/CMakeLists.txt`) without warnings
  (`-w`), at `-O2`, with `ports/common/python/td_nn_io.h` included first.
  That header sends the library's `printf`, `fprintf` and `perror` output to
  the `nn` module, which raises the last error message as an exception,
  instead of to the terminal the desktop draws on.
* `ports/common/python/td_py_nn.c` is the `nn` Python module over it. Its
  documentation is the site's
  [Neural networks](https://tinydesk-project.github.io/#/shell/nn) page.

To update: copy `src/nn.c` and `inc/nn.h` from bnn over these, rebuild, and
run `ctest -R nn_works`.
