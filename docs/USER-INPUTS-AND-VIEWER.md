# Search and image-viewer controls

## Network request failures

A failed gallery, search, favorite, cover, or page-image request opens a small
three-choice menu: **Retry request**, **Back**, and **Reconnect Wi-Fi**. The
reconnect action explicitly disconnects the selected saved profile, waits for
APCTL to report the disconnected state, then reconnects and waits for a new IP
address before retrying the request. This is useful when the PSP's status page
still says it is online but the existing network route has stopped carrying
traffic.

## Image viewer

Press **SELECT** in the image viewer to open the translucent quick-options
panel. It contains:

- **Tate mode** on/off.
- A **scroll-speed slider** (1–10), adjustable with LEFT/RIGHT, the analog stick, or CROSS while the slider is
  selected. SQUARE does not change the slider.
- D-pad/analog scroll the image, **SQUARE + UP/DOWN** zooms smoothly (the zoom
  axis rotates to LEFT/RIGHT in Tate mode), L/R changes page, CROSS loads the
  full-size image, TRIANGLE returns to the gallery, and SELECT closes the
  panel. Tate mode rotates the scrolling axes and uses its portrait viewport
  when calculating fit-to-screen zoom.

Each page automatically starts at the percentage that fits its decoded image
inside the active viewport. That percentage is not necessarily 100%: small
images may be enlarged, while large images are reduced. Switching Tate mode
recalculates the fit percentage when the image is still in fit-to-screen mode.

The page/zoom text, optional free-memory readout, and SELECT panel use
translucent backings so artwork remains visible behind them. The free-memory
indicator remains rotated and repositioned in Tate mode.

## Thumbnail loading

Settings contains **Load gallery-list thumbnails**, which defaults to **OFF**.
When off, latest/popular/search result lists, favorites, and gallery-detail
covers do not fetch cover or thumbnail images. When on, the selected gallery's
detail screen reuses the already-downloaded and decoded list thumbnail instead
of fetching and decoding the cover again. The image viewer still downloads the
requested page preview once because it is a separate page image, not the
gallery-cover thumbnail.

## Search input and history

Settings switches the keyboard between **Danzeff** (default) and **Sony OSK**.
Danzeff uses the analog stick to select a 3×3 cell and TRIANGLE/SQUARE/CROSS/
CIRCLE to choose one of its four characters. LEFT/RIGHT moves the text cursor;
L switches between letters and numbers; holding R applies shift. UP deletes,
DOWN or START submits, and SELECT cancels. Its character map and key behavior
are adapted from PSP-Archive/Danzeff, but the keyboard is drawn using the app's
existing font and loads no keyboard PNG assets.

The Search menu remembers up to 12 recent queries in `search_history.txt` next
to the EBOOT. Select a previous query to run it again, or choose **Clear search
history** to erase the saved list.
