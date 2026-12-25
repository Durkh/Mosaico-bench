# Output scrollback

Deferred during Banana Pi M5 acceptance on 2026-12-25. The browser could replay the first boot line, but the device showed only the latest 14 rows. The goal is to read the entire retained boot log on the Mosaico while UART capture continues.

## Proposed interaction

Keep the 41-column, 14-row Output layout and existing terminal controls. Swipe down over the text to read older rows and up for newer rows. The first drag stops automatic following. Show a thin position indicator and a Live button that returns to the newest output. Browsing must never send UART input.

## Implementation and verification

- [ ] Confirm gestures and how Live shares space with Pause and Resume before coding.
- [ ] Give the panel a separate history cursor. Use sparse checkpoints at valid record boundaries with enough text parser state to reconstruct wrapped rows. Bound memory and work per refresh. Measure both against a full 4 MiB recording.
- [ ] Keep the viewed rows stationary as new bytes arrive. If the ring overwrites them, show the loss and move to the oldest retained output. Invalidate history on clear. Preserve live capture and browser replay.
- [ ] Test wrapping, split control sequences, gaps, clear, and concurrent arrivals on the host. Validate gestures, control hit areas and rounded corners in the native GSP simulator.
- [ ] Repeat the M5 boot capture on hardware. Compare the earliest retained line with Download text, browse during incoming output, and verify Live catches up without loss. Check stack and memory under load.
