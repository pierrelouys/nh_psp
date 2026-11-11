# NHPSP app test plan

1. Boot and connect. With one saved Wi-Fi connection it should auto-connect; with several it should show a picker. Also test: pick a bad profile and confirm you can go back and choose another.
2. Verify the latest screen shows gallery covers and does not create thumbnail/page files in `cache/` in the app folder.
3. Open a latest gallery with X. Confirm metadata loads and page 1 downloads only after opening.
4. Move through pages. Confirm each page is downloaded only when selected.
5. Use L/R to step through FIT, 50%, 65%, 80%, 100% zoom and D-pad to pan.
6. Return with Triangle. Confirm no chained Triangle action occurs.
7. Press Square on the latest screen, enter `403485`, press Start, and confirm that gallery opens directly.
8. Navigate latest-results pages with L/R.
