# Asset credits

Every third-party asset here comes from [Poly Haven](https://polyhaven.com) and is
licensed **CC0 1.0 Universal** (public domain dedication,
https://creativecommons.org/publicdomain/zero/1.0/). No attribution is required; it is
recorded anyway so the sources can be found again. Downloaded 2026-12-12 with curl from
the public Poly Haven API (`https://api.polyhaven.com/files/<id>`), generic user agent.

| Output | Poly Haven asset | Author | Files used (URL) | Licence |
|---|---|---|---|---|
| `textures/walnut_*` | `black_walnut_veneer_02` (Black Walnut Veneer 02, 1 m x 1 m) | Jenelle van Heerden | `https://dl.polyhaven.org/file/ph-assets/Textures/jpg/8k/black_walnut_veneer_02/black_walnut_veneer_02_diff_8k.jpg`, `..._nor_gl_8k.jpg`, `..._arm_8k.jpg`, `https://dl.polyhaven.org/file/ph-assets/Textures/png/8k/black_walnut_veneer_02/black_walnut_veneer_02_disp_8k.png`; displacement scale read from `https://dl.polyhaven.org/file/ph-assets/Textures/blend/1k/black_walnut_veneer_02/black_walnut_veneer_02_1k.blend` | CC0 |
| `textures/oak_*` | `red_oak_veneer` (Red Oak Veneer, 1 m x 1 m) | Jenelle van Heerden | `https://dl.polyhaven.org/file/ph-assets/Textures/jpg/8k/red_oak_veneer/red_oak_veneer_diff_8k.jpg`, `..._nor_gl_8k.jpg`, `..._arm_8k.jpg`, `https://dl.polyhaven.org/file/ph-assets/Textures/png/8k/red_oak_veneer/red_oak_veneer_disp_8k.png`; displacement scale read from `https://dl.polyhaven.org/file/ph-assets/Textures/blend/1k/red_oak_veneer/red_oak_veneer_1k.blend` | CC0 |
| `textures/brass_floor_*`, `textures/brass_*` (wear / smudge layer only) | `blue_metal_plate` (Blue Metal Plate, 2.5 m x 2.5 m) | Rob Tuytel | `https://dl.polyhaven.org/file/ph-assets/Textures/jpg/4k/blue_metal_plate/blue_metal_plate_rough_4k.jpg` (`..._nor_gl_4k.jpg` was downloaded but is not used) | CC0 |
| `env/studio.hdr` | `brown_photostudio_04` (Brown Photostudio 04) | Sergej Majboroda | `https://dl.polyhaven.org/file/ph-assets/HDRIs/hdr/1k/brown_photostudio_04_1k.hdr` | CC0 |

## What was changed

- **Walnut, oak**: a 1216 px region of the 8k maps (about 148 mm of veneer) is cropped,
  made seamless by a cross-fade over 192 px, kept at the source's physical scale (8.19
  px/mm), colour graded (walnut darker chocolate-brown, oak toward a smoked, greyer amber),
  normals softened to read as lacquered, roughness remapped to 0.30-0.45 (satin lacquer).
  Grain runs along texture U.
- **Walnut, oak height / normal / ORM / grain** (`*_height.png`, `*_normal.png`,
  `*_orm.png`, `*_grain.png`): the 16-bit displacement map, same crop and seamless blend,
  high-passed to remove sheet undulation and mixed with band-passed albedo luminance. The
  normal is rebuilt from that height and blended with the source normal. Roughness and
  occlusion are derived from the height (oiled open-pore finish). The grain direction comes
  from the albedo's structure tensor. Details are in `docs/assets.md`, "Wood relief".
- **Brass, brass floor**: Poly Haven has no brass, bronze or clean brushed-metal texture.
  The brass sets are **derived**: only the low-frequency wear variation of
  `blue_metal_plate` (its roughness map, a seam-free region, made seamless) is used, and
  the albedo is recoloured to brass, about sRGB (200, 160, 90), with a slightly browner
  patina tone in the worn areas. The fine scratches (both sets) and the brushing (frame
  set) are generated procedurally by `tools/make_textures.py`.
- **ball_scuff.png**: fully procedural (no source asset).
- **studio.hdr**: 1024x512 as published, graded slightly warm (R x1.06, B x0.88), and
  luminance above 6x the median soft-clipped (log knee) so no small intense source remains.

Author names are from the Poly Haven API `/info/<id>` endpoint (`authors` field).
