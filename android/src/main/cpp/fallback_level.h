// SPDX-License-Identifier: Apache-2.0
//
// Built-in level used when the APK carries no levels/first_drop.json (the asset
// workstream's file is optional). Same schema as levels/*.json (docs/CONTRACT.md):
// two decks (the walnut top deck and the implied brass lower floor), three
// circular holes, a few oak walls, one gem tucked under the deck's overhang and
// an exit on the lower floor.
#pragma once

static const char kFallbackLevelJson[] = R"JSON({
  "name": "Built-in Fallback",
  "interior": { "width": 0.150, "height": 0.068 },
  "floor_z": -0.020,
  "lid_z": 0.010,
  "ball": { "radius": 0.0045, "start": [-0.060, 0.022, -0.0005] },
  "solids": [
    { "id": "deck0", "kind": "deck", "material": "walnut",
      "min": [-0.075, -0.034, -0.0045], "max": [0.075, 0.034, -0.0005] },
    { "id": "uw_a", "kind": "wall", "material": "oak",
      "min": [-0.030, -0.034, -0.0005], "max": [-0.0265, 0.010, 0.0045] },
    { "id": "uw_b", "kind": "wall", "material": "oak",
      "min": [0.006, -0.010, -0.0005], "max": [0.0095, 0.034, 0.0045] },
    { "id": "lw_a", "kind": "wall", "material": "oak",
      "min": [-0.075, -0.004, -0.020], "max": [0.030, -0.0005, -0.012] }
  ],
  "holes": [
    { "solid": "deck0", "shape": "circle", "center": [-0.045, -0.020], "radius": 0.0065 },
    { "solid": "deck0", "shape": "circle", "center": [-0.010, 0.020], "radius": 0.0065 },
    { "solid": "deck0", "shape": "circle", "center": [0.045, -0.015], "radius": 0.0065 }
  ],
  "gems": [
    { "id": "g_under", "pos": [0.022, 0.012, -0.0165], "radius": 0.003 }
  ],
  "exit": { "pos": [0.062, 0.020, -0.020], "radius": 0.006 }
}
)JSON";
