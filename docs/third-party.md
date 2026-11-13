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

The optional Danzeff search keyboard adapts the character map and controller
behavior from <https://github.com/PSP-Archive/Danzeff> (3×3 analog selection,
four face-button choices, L/R modifiers, and text cursor controls). Its display
is rewritten to use the app's existing font and a small static character table;
none of the original twelve keyboard PNGs are loaded, and no image assets are
allocated for the keyboard.
