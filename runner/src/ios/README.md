# iOS/iPadOS host adapter — initial implementation

This directory adds an SDL3 iOS callback entry point and a mobile lifecycle/input boundary without changing the desktop host.

The game target supplies snesrecomp_ios_game() and a SnesIOSHostGame descriptor. Its run_frame callback must perform exactly one forward guest simulation tick, applying both pad masks at the deterministic frame boundary. Rollback resimulation must continue through the framework's existing rollback replay callback, not through the app-iteration path.

The adapter starts the game once, suspends simulation on background entry, resumes on foreground entry, OR-combines touch and physical-controller masks for each player, presents independently of simulation, and stops the adapter on termination.

## Integration still required

This is not yet a complete port of SnesDesktopHostGame. The desktop host's main loop still owns shared setup, frame execution, netplay admission, overlays, audio, and presentation state. Those responsibilities must be extracted behind platform-neutral host operations before this adapter can boot the existing SMW title. Engine initialization, rollback bindings, native rendering, SDL touch routing, and the iOS audio-session adapter are not wired here.

Do not advertise this as a runnable game or IPA. Build and runtime validation must follow the shared-frame extraction and title-adapter work.
