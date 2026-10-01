The GitHub Actions workflow checks out justus2510/tiny-webp with actions/checkout
and copies tiny_webp.h here before building. The PSP source tree does not rely on
curl, wget, or git being installed inside the pspdev container.
