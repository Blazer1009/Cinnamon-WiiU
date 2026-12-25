# Changelog

## v1.3.1 RC2 (Beta 25) — 2026-12-24

Unofficial Wii U maintenance release candidate based on upstream Cinnamon v1.3, commit [552d765](https://github.com/Project-Sunshine-Native/older-cinnamon/commit/552d76528183b124f504988ab7c883b0d5dc4877).

### Fixes

- Correct string ownership, copying and self-assignment in the VM, including script arguments and built-in variable writes.
- Improve Wii U audio synchronization and assign distinct playback handles to new sounds.
- Process collision events in object order, correcting the repeated water-entry sound at overlapping platforms in Waterfall. Confirmed on Wii U hardware.
- Stop dispatching new gameplay events after a pending room transition, preventing the Mad Dummy game-over reload softlock. Confirmed on Wii U hardware.
- Improve compatibility with the tested devkitPro GCC 16.2.0 toolchain and WUT thread-entry signature.

### Performance

- Optimize VM dispatch, string/variable handling and variable lookups.
- Adjust Wii U renderer batching and synchronization.
- Reported Snowdin room 57 performance improved from approximately 20 FPS to 27.22 FPS (about 36%). This is a room-specific observation, not an average across the game.

### Diagnostics

- Add frame timing and VM/draw profiling, allocator and GPU-wait diagnostics, and audio diagnostics.
- Add crash-handler and watchdog instrumentation to help investigate freezes.
- Remove temporary script dumps and water-state tracing used during investigation.

### Test status and limitations

- Tested on physical Wii U hardware using the tester's own game files. Progress reached the Hotland laboratory and Mettaton quiz encounter.
- The previously reproducible Waterfall trouble spots and Mad Dummy reload were passed in later builds.
- Intermittent hard freezes with buzzing audio remain unresolved; short audio disturbances have also been reported.
- Other upstream issues, later areas and all game routes have not been fully regression-tested.
- Diagnostic logging remains enabled. This is a release candidate, not a claim of full stability.

### Credits

Original Cinnamon developers and contributors (Project Sunshine Native), Blazer1009 for the unofficial maintenance project and hardware testing, with development assistance from ChatGPT and Claude. UNDERTALE is by Toby Fox.

The original license and upstream history are retained. This project distributes the runner, not UNDERTALE game data, music, recordings or other proprietary game assets.
