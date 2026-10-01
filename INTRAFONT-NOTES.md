# intraFont integration notes

The font renderer uses intraFont as intended: intraFont generates 4-bit paletted glyph textures and renders them through the PSP GU. The NHPSP font flush therefore enables GU_TEXTURE_2D and GU_BLEND and configures alpha blending before calling intraFontPrint().

Do not replace this with CPU glyph blitting or disable GU texture state around intraFontPrint().

Fonts are loaded on demand. Latin uses INTRAFONT_CACHE_ASCII; Japanese and Chinese use MED; Korean uses ALL. The app does not embed font data.
