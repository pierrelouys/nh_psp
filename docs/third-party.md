# Third-party sources

`third_party/tiny_webp.h` ([justus2510/tiny-webp](https://github.com/justus2510/tiny-webp), `master`)
is not stored in the repo.

- **CI** checks the repository out with `actions/checkout` and copies the header in before building, so
  the pspdev container does not need curl, wget or git for it.
- **Local builds** (`make`, `make PSPLINK=1`, `tools/psplink/run.sh`) fetch it with curl on first use.
  Override the source with `make TINY_WEBP_URL=...`, or drop your own copy at `third_party/tiny_webp.h`.


The supplied `GBFileSelecter004` PSP homebrew reference contributes the embedded
Naga10 bitmap tables and Unicode map. Latin and supported Japanese text use
Naga10. Unsupported characters (including Chinese and Korean) render as a
safe replacement glyph; no system font library is required.
