# DXR Marble icon kit (DisplayXR brand v3)

Subject: `../marble_subject_a_clean.png` (chrome ball on a walnut corner piece). Tile: brass to walnut,
`#E8B86A` (top left) to `#7A4A22` (bottom right). Built with the brand v3 generator's own tile, screen,
shadow and native small-size code, so it matches the other DXR app icons. Do not edit these PNGs by
hand: regenerate them.

| Kit file | Copy to | Role |
|---|---|---|
| `res/drawable-{mdpi,hdpi,xhdpi,xxhdpi,xxxhdpi}/ic_launcher_background.png` | `android/src/main/res/` (same subpath) | adaptive background (gradient tile), 108 dp |
| `res/drawable-*/ic_launcher_foreground.png` | same | adaptive foreground (screen + subject, inside the 66 dp safe zone) |
| `res/drawable-*/ic_launcher_monochrome.png` | same | themed-icon layer (Android 13+) |
| `res/mipmap-anydpi-v26/ic_launcher.xml`, `ic_launcher_round.xml` | same, replacing the existing files | adaptive-icon definitions pointing at the three drawables |
| `res/mipmap-{mdpi..xxxhdpi}/ic_launcher.png`, `ic_launcher_round.png` | same | legacy launcher icons, 48 to 192 px |
| `store/play_store_512.png` | store listing (not an app resource) | 512, opaque, full-bleed |
| `displayxr/icon.png` | next to the app's DisplayXR manifest | `icon`: 2D logo, 512x512 |
| `displayxr/icon_sbs.png` | same | `icon_3d`: two-view logo, 1024x512, `icon_3d_layout: "sbs-lr"` |
| `displayxr/icon_sbs_128.png` | optional | the same two-view logo at 128 px per view |
| `checks/anaglyph_{512,128}.png` | do not ship | red/cyan check of the 3D logo (red = left) |

Notes:
- After copying, delete the old `res/drawable/ic_launcher_foreground.xml` (vector placeholder) so it
  does not shadow the new per-density foreground PNGs.
- 3D logo: tile and screen at zero disparity, subject in front by +6 px at 512 (+4 px at 128). There is
  one view of the subject, so the depth is a forward shift of the whole subject.
