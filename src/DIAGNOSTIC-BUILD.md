# Full-size WebP diagnostic build

This build preserves the normal application. At startup, after networking is initialized, it fetches gallery 4220912 from the live API and immediately downloads/decodes page 7 using the extension supplied by `pages[].path`.

If the HTTP request succeeds but decoding fails, the failure remains on screen until X. Pressing X then enters the normal application. If the image decodes, it is displayed immediately; X then enters the normal application.

No image extension is hardcoded. The diagnostic gallery/page number is the only fixed test target.
