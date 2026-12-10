## Highlights

- **More reliable native WMP streaming:** Improved stream startup synchronization with the native seek and playback clock, added frame pacing and optional audio synchronization, and strengthened audio/video registration with preroll buffering and enabled nudge/catch-up mechanisms.
- **More flexible audio compatibility:** Refactored the audio-routing policies and exposed them through a selector in Sound settings. Users can try different handling modes to accommodate a wider range of audio configurations and TV models.
- **Accurate stream diagnostics:** Corrected the statistics overlay so its audio/video codec and channel count reflect exactly what is passed to the TV firmware when the stream is active, independently of saved preferences, host negotiation, or earlier derived values.
- **Improved reliability across TV features:** Fixed repeated Smart Hub quick launches, enforced Samsung Smart Hub Preview's minimum publication interval, and hardened Ambilight capture against uninitialized frames and missing dimensions.
- **Interface and performance refinements:** Added new ambient backgrounds, improved the performance of the app background with a WebGL gradient for slower devices, and reorganized settings for clearer navigation.
