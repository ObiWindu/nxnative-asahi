# BOTW 1080p performance campaign

Load `fps1080p-performance`, `nxnative-regression-qa` and `botw-profile-fidelity`.

Establish a repeatable 15-minute BOTW gameplay route at 1920×1080 output and 1920×1080 internal render resolution, scale 1.0, no upscaling, no frame interpolation and no dynamic-resolution changes in the primary run.

Collect three warmed-cache runs, one cold-cache run and one 20-minute soak. Capture actual present intervals and CPU/GPU timings. Use `scripts/frame_time_analyzer.py` on the CSV. Report average FPS, p50/p90/p95/p99, 1% low, max frame time, dropped/missed presents, game-time drift, audio/video sync and image correctness.

Optimize only measured bottlenecks, one change at a time. Never trade correctness or simulation speed for an FPS result. Do not claim the >40 FPS target unless every strict criterion passes on the user's actual M2 variant.
