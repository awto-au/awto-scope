# scpi-parser (vendored)

- Upstream: https://github.com/j123b567/scpi-parser
- Commit: `886615902b2777b71860445305bfe5a3faef4f3e` (2026-03-20, `v2.3-8-g8866159`)
- Licence: BSD-2-Clause (`LICENSE`)
- Copied unmodified: `libscpi/inc/scpi/*.h` and `libscpi/src/*.{c,h}`. Upstream tests, examples and the Makefile are left out.
- Build options are set in `code/app/CMakeLists.txt`. The commands live in `code/app/src/remote/`.
- To update: copy the same files from a newer commit and change the commit line above.
