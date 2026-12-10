# Standard developer review

`tools/build_game.py --profile release --purpose developer` builds an optimized
HLE developer candidate with the standard review facade from the pinned
diagnostics component. The default purpose is `player`; it excludes the facade,
legacy TCP listener and forensic histories. Enabling private controls in a
player build is rejected. Player packaging rejects developer artifacts.

The normal launcher still owns Play. After it returns, the desktop host
publishes the runtime endpoint and polls on its owner thread, including while
paused. The endpoint environment is absent in ordinary development runs, so
they create no review socket. Panel detach leaves the runtime alive. Explicit
quit uses ordinary host shutdown after the shared reply drains.

Prepare accepts an optional native snapshot `state` path. Native snapshot
identity and eligibility guards remain authoritative. A failed restore reports
`failed`; no state compatibility override is added. Without a snapshot it
reports `cold_start`. Readiness follows actual presentation. Restart relaunches
through normal Play, preserving launcher ownership and clean title startup.

Resume releases the host input script, forced script writes, headless input
schedule, legacy controller overrides and latched local buttons before live
input resumes. It preserves normal recording and mod choices. Local preparation,
pause and resume are refused during netplay.

The supplied review profile owns config.ini and native save roots. Ordinary
player settings and saves are not used.

Presented PNG capture reads the complete main client. OpenGL observes its
swapped front buffer; SDL re-presents the retained texture with the same
rectangles and reads before swap. Neither capture executes a guest frame or
captures the desktop. Titles declaring secondary player windows advertise no
automatic capture; those pictures remain manual, so a partial main-window image
is never presented as a complete capture. PNG encoding, protocol parsing, transport and endpoint
publication stay in the shared component.
