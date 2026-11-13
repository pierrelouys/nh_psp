# NHPSP app test plan

1. Boot and connect. With one saved Wi-Fi connection it should auto-connect; with several it should show a picker. Also test: pick a bad profile and confirm you can go back and choose another.
2. Verify the latest screen shows gallery covers and does not create thumbnail/page files in `cache/` in the app folder.
3. Open a latest gallery with X. Confirm metadata loads and page 1 downloads only after opening.
4. Move through pages. Confirm each page is downloaded only when selected.
5. Open pages with both smaller and larger source dimensions. Confirm each starts at its calculated fit-to-screen percentage (which may be above or below 100%), then pan and zoom.
6. Repeat with Tate mode enabled. Toggle Tate mode while still at fit and confirm the fit percentage is recalculated for the rotated viewport. Pan large images in both directions and compare responsiveness with Tate mode off; Tate should no longer feel markedly slower.
7. Open the SELECT panel. Confirm LEFT/RIGHT and analog adjust scroll speed, Square does not change it, and the old instruction lines are absent.
8. Return with Triangle. Confirm no chained Triangle action occurs.
9. Press Square on the latest screen, enter `403485`, press Start, and confirm that gallery opens directly.
10. Open Latest and confirm the first API page is shown without a PAGE 2 badge; press R and confirm PAGE 2 appears only after moving to the second API page. Navigate back with L.
11. Check Search and Favorites page badges too; their labels must match the actual page (no off-by-one).

## Gallery thumbnail reuse

- Turn **Load gallery-list thumbnails** on and open a gallery from latest, popular, or search results.
- Confirm the detail screen displays the already-loaded list thumbnail without a second cover HTTP request or image decode. With logging enabled, `diag.log` should contain `COVER ... reused decoded list thumbnail`.
- Open the reader. Confirm its page-1 preview is still fetched once from the page-thumbnail endpoint; it is a separate image resource from the gallery cover.
- Repeat with list thumbnails disabled: list and detail screens should not fetch optional cover thumbnails, while the reader should still fetch its page preview.

## Danzeff keyboard layout

- Set Search input to **Danzeff** and open the search keyboard.
- In every 3x3 key cell, verify the four character positions match the PSP face buttons: Triangle above, Cross below, Square left, Circle right. There should be no `T:`, `S:`, `X:`, or `O:` prefixes.
- Verify the same layout in letters, uppercase, numbers, and extra-symbol modes. Confirm `SP` and `DEL` remain legible where those actions are mapped.
- Select a cell with the analog nub and press each face button; verify the character entered matches the character at that button's physical position.
