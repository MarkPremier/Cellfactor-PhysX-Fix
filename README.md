# CellFactor: Revolution — PhysX fix (no AGEIA PPU needed)

CellFactor: Revolution (2007) uses AGEIA PhysX SDK **2.6.4** and treats a
PhysX PPU as mandatory: the three "Extreme Physics" maps (Reactor Processing
Core, Storage Facility, Eastern Weapons System Control) are locked and cloth /
fluid content is set up for hardware.

This replacement `PhysXLoader.dll` makes the game run all of it without the
PPU: rigid bodies and cloth on the **CPU** through NVIDIA's legacy PhysX runtime,
and (v4) **fluids on an NVIDIA GPU** through NVIDIA's PhysX 2.8.4 runtime, with an
automatic CPU fallback.

## CPU, GPU, or both?

The game is built on SDK 2.6.4, and NVIDIA's 2.6.4 runtime has no GPU path: on an
RTX 4080 SUPER it refuses every hardware scene. Its software solvers handle rigid
bodies, fluids and cloth on the CPU. NVIDIA's 2.8.4 runtime, though, runs fluids
on the GPU through CUDA, so v4 runs a second PhysX next to the game's and moves
the fluids there (see "GPU fluids (v4)").

## How it works

The game's `Engine.dll` checks for hardware by creating a 2.6.4 SDK and trying
to create a hardware scene. The shim sits in front of the original AGEIA loader
(kept as `real_PhysXLoader.dll`) and patches the PhysXCore vtables:

| Hook | Slot | Effect |
|---|---|---|
| `NxPhysicsSDK::createScene` | 4 | `NxSceneDesc.simType` (+0x30) HW → SW |
| `NxPhysicsSDK::getHWVersion` | 23 | reports `ATHENA_1_0` to the game |
| `NxPhysicsSDK::getNbPPUs` | 24 | reports 1 PPU to the game |
| `NxScene::createFluid` | 90 | clears `NX_FF_HARDWARE` (0x10) at `NxFluidDesc+0x104` |
| `NxScene::createCloth` | 99 | clears `NX_CLF_HARDWARE` (0x2000) at `NxClothDesc+0xE8` |
| `NxScene::simulate` / `fetchResults` | 104 / 106 | GPU fluid sync and step; timing with `PerfLog=1` |
| `NxScene::releaseFluid` | 91 | releases the fluid's GPU twin (GPU fluids) |
| `NxPhysicsSDK::releaseScene` | 5 | releases the scene's GPU twin (GPU fluids) |
| `NxFluid::getWorldBounds` | 55 | answers with the GPU twin's bounds (GPU fluids) |

The engine releases its first SDK after the hardware check, and that **unloads
PhysXCore**. The real SDK then comes from a freshly mapped copy with clean
vtables, so the shim re-checks and re-patches every SDK and scene it sees. v1
patched only once, so the main scene was created unhooked and failed.

The slot numbers and offsets were found by reverse engineering NVIDIA's
`PhysX\Engine\v2.6.4\PhysXCore.dll` (dated 2013-06-04). The shim checks each
function's RVA before patching, and skips any that don't match unless
`ForceSlots=1`.

## CPU performance (v3)

Most maps run at 150–250 physics fps on the CPU. **Eastern Weapons System
Control** dropped to 3–25 fps. A sampling profile (`Profile=1`) put almost all of
the time in PhysXCore's software emulation of the PPU fluid pipeline, in an
x87 loop that tests fluid particles against the planes of every convex shape
nearby. Only the silo-trap fluid (`CellFactor\Fluids\silotrap.fef`) causes it,
for two reasons:

* `motionLimitMultiplier` is 7, so the region searched for colliding shapes is
  huge (the level's other fluids use 1.4–3.0).
* It collides with dynamic shapes. Debris and ragdoll parts pile up near it
  over a match, so it got slower the longer the map ran.

v3 fixes it with two settings, both enabled by default:

* `FluidMaxMotionLimit=3` caps `NxFluidDesc.motionLimitMultiplier` (+0x4C).
* `FluidDynamicCollision=2` gives static-only collision (clears
  `NX_F_DYNAMIC` in `collisionMethod`, +0x88) to the fluids whose motion
  limit was capped. Only the silo trap is affected on the stock maps. Lava,
  fuel and nitro keep colliding with debris.

Eastern Weapons tests with bots, measured in 5-second windows:

| Setting | Run | Median fps | Worst | Windows < 30 fps |
|---|---|---|---|---|
| v2 (no change) | 150 s | 18 | 3.5 | 17 / 30 |
| `FluidMaxParticles=2000` | 150 s | 27 | 12 | 17 / 30 |
| cloth pressure + self-collision off | 90 s | 187 | 8 | 3 / 18 |
| motion cap 3 only | 300 s | 78 | 11 | 21 / 60 (sank after ~3 min) |
| motion cap 3 + 2500 particles | 300 s | 178 | 14 | 10 / 60 (sank after ~4 min) |
| **motion cap 3 + static-only (v3 default)** | 300 s | **190** | **73** | **0 / 60** |

The trade-off is that the silo-trap fluid no longer splashes off moving
objects, and particles in capped fluids can't move quite as far per step. The
blood and gore fluids (motion limit 7–25) would also be capped, although none
were created during bot matches. Set `FluidMaxMotionLimit=0` and
`FluidDynamicCollision=1` to restore the original behaviour.

Other NxFluidDesc offsets found (2.6.4): maxParticles +0x3C,
restParticlesPerMeter +0x40, restDensity +0x44, kernelRadiusMultiplier +0x48,
motionLimitMultiplier +0x4C, collisionDistanceMultiplier +0x50,
packetSizeMultiplier +0x54, simulationMethod +0x84, collisionMethod +0x88.

## GPU fluids (v4)

With `GpuFluids=1` (the default) every game fluid becomes two objects:

* **A 2.6.4 stub.** The game gets it back from `createFluid`, so every call the game
  makes on it still works. A trace of real matches (`FluidTrace=1`) shows what the
  game uses: emitter `setGlobalPose`, `setFlag`, `setRate`, velocity, lifetime and
  random spread; `setExternalAcceleration` (every frame, from scripts); a few
  one-off material settings; and `getWorldBounds` (every frame, from the engine).
  The stub holds at most one particle, uses static collision and writes into a
  dummy buffer, so it costs nothing on the CPU.
* **A 2.8.4 hardware twin** in a twin scene, created from the game's original
  descriptor with no CPU caps. It writes its particles straight into the game's
  own particle buffer (position, life, density), where the renderer reads them.

Every game step, before the game's `simulate`:

* **Collision:** each actor of the game scene is copied into the twin once
  (static ones as static shapes, cooked meshes cached). Moving ones become
  kinematic actors and follow the game's poses. Actors that disappear are
  removed. Triggers and `NX_SF_FLUID_DISABLE_COLLISION` shapes are skipped;
  fluid drains, group collision flags, scene bounds, gravity and timing are copied.
* **Settings:** the stub's settings and emitters are read back and any change is
  applied to the twin.
* **The step:** the twin starts on its own thread and the game's `fetchResults`
  collects it. Particle densities the GPU leaves at 0 (non-SPH particles) are set
  to the rest density, because PhysX 2.6.4 always writes a real density and the
  game's fluid rendering depends on it.

Making it work needed a few things that aren't obvious:

* **Loading the right runtime.** `PhysX\Common\PhysXLoader.dll` (2.8.4) is loaded
  by full path, with an app GUID that the PhysX system software registers, so its
  installed 2.8.4.12 GPU core is used.
* **Allowing the GPU.** `NxPhysicsSDKDesc` defaults to `NX_SDKF_NO_HARDWARE`. While
  that flag is set, 2.8.4 reports no GPU.
* **Cooking.** The 2.8.4 cooking library isn't installed, so meshes are cooked with
  the installed **2.8.3** `PhysXCooking.dll`, whose output 2.8.4 accepts.
* **Field names.** 2.6.4 "adhesion" is 2.8.4 "dynamic friction", and the restitution
  fields were renamed too. The two runtimes' flag values match.
* **Address space.** `Reality.exe` must be **large address aware**. The game is
  32-bit and uses about 1.7 GB of its 2 GB on Fueling Station with CPU fluids.
  CUDA plus 2.8.4 adds about 400 MB, so it ran out of address space and crashed
  in `RenderSystem_D3D9.dll`. With the flag set (the "4 GB patch") it has 4 GB on
  64-bit Windows. Without the flag the shim keeps fluids on the CPU and logs why.

If anything on the GPU side fails, the fluid is created on the CPU as in v3. That
covers no CUDA, PhysX processor set to CPU in the NVIDIA control panel, cooking,
the twin scene or the twin fluid.

Verified on an RTX 4080 SUPER, with bots and the game in a window. Each map ran
for 150-180 s:

| Map | Fluids on GPU | Moving actors copied | Sync + GPU wait per step | Errors |
|---|---|---|---|---|
| Eastern Weapons | 1 (silo trap at motion limit 7, full collision) | ~1,070 | 0.10 + 0.04 ms | none |
| Reactor Processing Core | 5 (4 lava + 1 created/released mid-match) | ~585 | 0.07 + 0.02 ms | none |
| Storage Facility | 3 | ~1,290 | 0.12 + 0.07 ms | none |
| Fueling Station | 3 | ~1,030 | 0.11 + 0.04 ms | none |
| Proving Grounds | 1 (created/released) | ~480 | 0.05 + 0.02 ms | none |

In the windowed runs the physics rate was limited by the window, not by physics:
about 142 steps/s in the foreground and about 50 in the background. Before v3,
the silo trap's original settings held Eastern Weapons to 3-25 fps on the CPU.

What the GPU twin doesn't do:

* **Two-way collision.** Fluid can't push moving objects. The game's fluids don't
  use it (`NX_FF_COLLISION_TWOWAY` isn't set).
* **Unused API.** `addParticles`, screen-surface meshes and frame-shape emitters
  aren't mirrored, because the traced matches never used them.

## Install

Download the zip from the [Releases](../../releases) page. It contains the built
`PhysXLoader.dll`, `INSTALL.txt` and the 4 GB script. Files go in
`...\Cellfactor Revolution\System\`:

1. Rename the game's `PhysXLoader.dll` to `PhysXLoader.dll.original` (a backup).
2. Copy the new `PhysXLoader.dll` in. That's all: since v4.1 the shim loads
   NVIDIA's PhysX engine itself. It reads `PhysXCore Path` from
   `HKLM\SOFTWARE\AGEIA Technologies` and loads `v2.6.4\PhysXCore.dll`, as the
   AGEIA loader did. If an older install left `real_PhysXLoader.dll` (the
   original, renamed) in the folder, the shim still uses that.
3. NVIDIA's PhysX legacy system software must be installed. It provides
   `Engine\v2.6.4\PhysXCore.dll`, and the 2.8.4 GPU runtime under `Engine\` and
   `Common\`.
4. For GPU fluids, double-click `Enable-4GB.cmd` in the same folder. It sets the
   large-address-aware flag in `Reality.exe` (bit `0x20` of the PE file header
   characteristics) and keeps a backup as `Reality.exe.bak`. Without the flag,
   fluids stay on the CPU.

Uninstall: put `PhysXLoader.dll.original` back as `PhysXLoader.dll`, and copy
`Reality.exe.bak` over `Reality.exe`.

The release files are kept in `release/` in this repo.

## Settings — `System\PhysXShim.ini` (created on first run)

```ini
[Shim]
FakeHardware=1          ; report a PPU (unlocks Extreme Physics maps)
ForceSoftware=1         ; run HW scenes / fluids / cloth on CPU
Log=1                   ; write System\physx_shim.log
ForceSlots=0            ; patch even on an unknown PhysXCore build (unsafe)
GpuFluids=1             ; fluids on an NVIDIA GPU via PhysX 2.8.4 (0 = CPU, v3)
; the next three only apply to fluids running on the CPU
FluidMaxMotionLimit=3   ; cap fluid motionLimitMultiplier (0 = off)
FluidDynamicCollision=2 ; 1 = all, 0 = none, 2 = not for motion-capped fluids
FluidMaxParticles=0     ; cap fluid maxParticles (0 = off)
ClothSelfCollision=1    ; 0 = strip cloth self-collision (saves CPU)
ClothPressure=1         ; 0 = strip pressure (inflatable) cloth
PerfLog=0               ; 1 = log physics fps / step time every 5 s
Profile=0               ; 1 = log PhysXCore hot spots in slow windows
FluidTrace=0            ; 1 = count calls on the game's NxFluid / NxFluidEmitter
```

## Build

Run `build.bat`. It needs Visual Studio with the x86 C++ tools and produces a
32-bit `PhysXLoader.dll`.

GPU fluids need the PhysX 2.8.4 and 2.6.4 SDK headers. Without them, `build.bat`
produces a CPU-only build. Each SDK is compiled in its own file
(`bridge284.cpp`, `mirror264.cpp`), and they talk through plain C structs in
`bridge284.h`:

```bat
set PHYSX284_SDK=...\physx-sdk2.8.4\SDKs
set PHYSX264_SDK=...\PhysX_2.6.4_SDK_Core\SDKs
build.bat
```

`slots264.h` (slot names for `FluidTrace`) was generated from the 2.6.4 headers.

## Verified (2026-12-01)

* The main menu has no scripting exceptions (v2).
* Reactor Processing Core auto-loaded via `CF_StartMap` and ran a bot
  deathmatch. 5 fluids (flags 0x1B) and 17 cloths (flags 0xB0C0) were converted
  to software, and all of them were created successfully. Breakables and
  PhysX kills worked (see `test-reactorprocessingcore.png`).
