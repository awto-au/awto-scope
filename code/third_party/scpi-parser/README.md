# scpi-parser (vendored)

- Upstream: https://github.com/j123b567/scpi-parser
- Commit: `886615902b2777b71860445305bfe5a3faef4f3e` (2026-03-20, `v2.3-8-g8866159`)
- Licence: BSD-2-Clause (`LICENSE`)
- Copied from upstream, then patched as below: `libscpi/inc/scpi/*.h` and `libscpi/src/*.{c,h}`. Upstream tests, examples and the Makefile are left out.
- Build options are set in `code/app/CMakeLists.txt`. The commands live in `code/app/src/remote/`.
- To update: copy the same files from a newer commit and change the commit line above.

## Local patch (awto-2000#281: no soft double, no libc float printf)
- Active only when `SCPI_FLOAT_TO_STR=<fn>` is defined (set in `code/app/CMakeLists.txt`); otherwise upstream behaviour.
- `config.h`: `scpi_real_t` (float with the define, else double); `SCPIDEFINE_floatToStr/doubleToStr` call `<fn>`; strtof replaces strtod.
- `scpi_real_t` replaces `double` in `types.h`, `parser.{h,c}`, `expression.{h,c}`, `utils.{h,c}`, `utils_private.h`; the `*Double` API names are unchanged and take float.
- `utils.c`, `utils_private.h`: `scpi_ecvt`/`SCPI_dtostre` compiled out with the define.
- To update: copy upstream files, re-apply with `git diff` of the commit that introduced this section.
