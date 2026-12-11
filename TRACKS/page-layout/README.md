# Web page layout — 4WD4M (3.0.15)

The car's `/` page is baked into `WebPage.h`. These images are the evidence for
the mobile-layout fix.

| File | What it shows |
|---|---|
| `before-4wd-mobile.jpeg` | Phone landscape before 3.0.15. Two 210 px rails, two pads; the right pad overlaps the network rail and `IP/SSID/Hotspot/Bcast/Heap/Conn` is clipped off-screen. |
| `before-4wd-fullscreen.jpeg` | Same page in full screen; clipping is unchanged. |
| `after-4wd-mobile-800x360.png` | After 3.0.16 at the phone's CSS viewport (800×360). Rails tighten to 108 px, BOTH d-pads stay (per owner), tiles shrink, header/slider/hint all fit. |
| `after-4wd-wide-1600x716.png` | After 3.0.15 at 1600×716. Wider screens keep the approved two-pad deck, now centred with both rails fully visible. |

Breakpoint: `@media (orientation:landscape) and (max-width:1000px)` in
`WebPage.h`. Both above and below it the deck keeps BOTH pads (owner request:
"keep 2 d pads like before to both cars"); below it the rails tighten to 108 px
and the tiles shrink so the two crosses plus both rails still fit a phone in
landscape.

These were rendered from the extracted `WebPage.h` markup with headless Chrome
at the stated sizes; the live car's page uses the same markup.
