# iOS/iPadOS host adapter — initial implementation

This directory adds an SDL3 iOS callback entry point and a mobile lifecycle/input boundary without changing the desktop window/event loop.

## Shared simulation boundary

The ordered forward-frame transaction is extracted to src/desktop/host_frame.c. The desktop host now calls that transaction, and the iOS target compiles the same implementation. It brackets the frame's before hook, input-word preparation, the actual guest/run-ahead operation, and the frame-end hook. The engine-only entry points are now behind src/desktop/host_engine.c: both hosts can use the same game-registration → ROM-path → SnesInit boot sequence and the same one-frame RtlRunFrame entry point. Netplay forward ticks and rollback replay also use shared host_frame.c transactions. Rollback replay brackets replay-state/pixel suppression, the title's before hook, guest execution, raster IRQ/HDMA callbacks, and host-state restoration without presenting a discarded frame. Platform-specific event handling, pacing, audio-device ownership, and presentation remain outside it.

A mobile title adapter supplies snesrecomp_ios_game() and a SnesIOSHostGame descriptor. Its run_frame callback must call the shared frame transaction (or an equivalent title adapter around it) exactly once per forward tick, applying both pad masks at the deterministic guest-frame boundary. Rollback resimulation must continue through the framework's existing rollback replay callback, never through app iteration.

The lifecycle host starts the adapter once, suspends simulation on background entry, resumes on foreground entry, OR-combines touch and physical-controller masks independently for both players, invokes presentation independently of simulation, and stops the adapter on termination.

## Integration still required

This is not yet a complete port of SnesDesktopHostGame. The title-descriptor startup policy is now normalized by the shared `desktop/host_startup.c` helper (window/launcher identity, build version, simulation rate, and default SNES field dimensions), rather than being recomputed inline by the desktop entry point. The desktop host now calls the shared engine boot and guest-frame entry points; it still owns the platform loop and combines engine boot with desktop window/audio/renderer initialization. Substantial loop-owned features (netplay admission, overlays, pacing, input polling, and audio ownership) have not yet been moved behind reusable platform operations. The title's snesrecomp_ios_game() adapter, rollback binding, native renderer/surface, SDL touch/controller event routing, and iOS audio-session adapter are not wired here. The desktop host has been moved to the shared engine entry points, but the full application-independent simulation policy is still incomplete: netplay admission/catch-up, rollback callback ownership, run-ahead selection, input aggregation, raster capture and simulation pacing still need to be expressed as reusable operations before an iOS app can own the same complete session lifecycle.

Do not advertise this as a runnable game or IPA. Build and runtime validation must follow the remaining host extraction and title-adapter work.
