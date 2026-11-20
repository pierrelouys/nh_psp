# Leaving the app with the HOME button

HOME > Exit Game runs `exit_cb` (main.c) on the callback thread, which clears `g_running`. Before this change
only a few loops looked at that flag, so the app kept running (or sat in the HOME dialog) while a gallery list,
the reader or a download was active.

## Two parts
1. **Cooperative exit (normal case).** `ui_poll`, `ui_read_input`, `ui_wait_buttons_released`, `ui_error_choice`,
   `ui_wait_exit` and the Danzeff keyboard call `NH_EXIT_IF_REQUESTED()`. If `g_running` is clear they call
   `nh_exit_app()` on the main thread: wait (<= 4 s) for any Media Engine job, `net_stop()`, `image_shutdown()`,
   `ui_shutdown()`, `memprof_end()`, `sceKernelExitGame()`. `http_cancel_poll()` also aborts the in-flight transfer,
   so a download does not hold the exit up.
2. **Watchdog (places that do not poll input: a page decode, a download, the ME wait loop, the system keyboard).**
   `exit_cb` waits `EXIT_GRACE_MS` (3 s; 6 s if the cooperative exit has already started), then exits the game
   itself. It does not do this while `me_busy()`: the ME would keep writing into memory the system takes back.
   It waits up to 10 s more for the job, then exits regardless. A forced exit logs
   `EXIT forced by the HOME callback after Nms (...)`; a clean one logs `EXIT requested (HOME > Exit Game)`.

## Test
Press HOME > Exit Game in: main menu, gallery list, gallery detail, reader (idle), reader during a full-page decode,
reader during a download, search keyboard (both), settings. Expect the `EXIT requested` line (or `forced` after ~3 s
for decode/download/keyboard) as the last line of `nhpsp.log`.
