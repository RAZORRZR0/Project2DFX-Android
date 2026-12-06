# Project2DFX for GTA San Andreas Android 2.11

The San Andreas part of [Project2DFX](https://github.com/ThirteenAG/III.VC.SA.IV.Project2DFX) by ThirteenAG, for the classic Android release (`com.rockstargames.gtasa` 2.11, arm64), as a [modloader-android](https://github.com/RAZORRZR0/modloader-android) plugin.

## What it does

- **Distant lights.** Every lamp, neon and traffic light listed in `SALodLights.dat` gets a corona that stays visible up to the far clip. Near a lamp, the game draws its own corona; the distant one takes over where the game's fades out. The lights follow the game's clock, the traffic light phases and the blink modes in the dat file.
- **View distance.** Metres added to the weather's far clip and fog start outdoors.
- **Draw distance.** The timecycle's LOD distance multiplier, outdoors.
- **Detail distance.** Raises the IDE draw distance of non-LOD objects (interiors excepted), up to 300 m.

## Settings

`SALodLights.ini` is written next to the plugin on the first run. Changes apply while the game runs (Mod Loader's live settings), except turning DistantLights on, DistantTraffic, DistantCars and DetailDistance, which apply at the next start.

| Key | Default | Effect |
|---|---|---|
| `DistantLights` | 1 | Distant coronas (0 = off) |
| `DistantLightSize` | 1.0 | Size of the distant coronas, 0.25 to 4 |
| `ViewDistance` | 500 | Metres added to the far clip and fog outdoors, 0 to 3000 (PC default 1000) |
| `DrawDistance` | 1.5 | LOD distance multiplier outdoors, 1 to 5 (PC default 2.5) |
| `DetailDistance` | 1.5 | Multiplier of object draw distances of 300 m or less, 1 to 4 (PC default 2). Read at game start |

The distance defaults are lower than on PC, to suit phones. A longer distance needs more streaming memory; the [Android Limit Adjuster](https://github.com/RAZORRZR0/III.VC.SA.LimitAdjuster-Android) raises it.

Also ported: the game's lamp coronas reach 300 m and traffic light coronas 550 m (so the distant ones hand over), point lights for the dat's NoDistance 2 lights, light pools under the lamps (drawn as the game's static shadows, not PC's Direct3D 9 shader), searchlight cones, `ShadowDistance` (the range of every static shadow), the sun's size growing with the far clip, detail distance past 300 m with the IPLs in that range streamed in, and distant 3D cars and boats with their lamps (`DistantTraffic`, `DistantCars`; the simulation and meshes are PC Project2DFX's).

**Not ported:** the longer grass and procedural object range. PC Project2DFX only lengthens it when a limit adjuster has raised the ProcObjects, PlantTriangles and PlantCollisionEntries pools, and no Android limit adjuster raises them yet.

## Install

Put `libSALodLights.so` and `SALodLights.dat` in `modloader/Project2DFX/`.

## Build

```sh
ML=/path/to/modloader-android ./build.sh
```

The build needs the Android NDK and a built modloader-android tree (it links `libmodloader.so` for ShadowHook and xDL). Game addresses come from exported symbols, and the plugin checks the libGame.so build id `84a3af6e60203efe45dc9f06b77ce5ca9e9dacc9`. It does nothing on any other build.

## Credits

- **ThirteenAG** and the Project2DFX contributors: Project2DFX, its design and `SALodLights.dat`.
- **RAZORRZR0**: the Android port.

GPLv3, like Project2DFX (see `LICENSE`).
