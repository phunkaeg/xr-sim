# Verification

## Direct runtime probe

`xrsim_probe` deliberately does not use the machine's active OpenXR runtime. It
loads the candidate DLL, negotiates the loader/runtime interface, and calls the
returned dispatch table. This isolates runtime defects from manifest, registry,
or headset configuration defects.

Each renderer test verifies:

1. Loader negotiation and an architecture-correct export.
2. Instance creation with the selected graphics extension.
3. System discovery and graphics-requirements query.
4. Session creation with the native binding.
5. Format enumeration and a triple-buffered 64x64 swapchain. D3D10, D3D11,
   D3D12, and Vulkan use a two-slice array to cover stereo-array clients.
6. Native swapchain-image enumeration with the correct structure type.
7. READY transition, session begin, and three complete frames.
8. Acquire, finite wait, release, frame end, and teardown ordering.
9. A command-channel menu up/down sequence across `xrSyncActions`, including
   first-sync behavior, no pre-sync leakage, stable repeated reads, edge
   clearing on a no-change sync, release-edge timing, and the zero-state rule
   for inactive action sets.

The headless test omits swapchain steps by design.

The probe checks begin without wait, a second wait blocked until begin,
discarding an unfinished frame with a fresh wait, and waking a parked
wait with `step off`. The graphics probe moves the head during a pipelined
wait and checks the original frame's located pose against its first sample.
Action tests cover left-only activation, the union of both hands, and an
undeclared action-set subaction path.

The graphics probes submit located left/right views, using a two-slice array
or a separate swapchain for each eye. They require rejection of a previously
unreleased image, a release before wait, and an out-of-bounds right-eye
rectangle before accepting a valid pair. D3D11 also exercises an accepted
color-and-depth pair and rejects incomplete or invalid depth metadata. The
basic renderer probes validate the submission contract. The optional XR-TAPE
integration probe additionally draws known D3D11 eye colors and verifies pixels.

The profile probe runs in a fresh process for each case because boot geometry
is intentionally immutable. In both x86 and x64 it verifies the unchanged
built-in defaults, explicit and state-directory profile discovery, distinct
per-eye dimensions and FOV from a valid profile,
and hard rejection of malformed JSON, non-finite angles, inverted/degenerate
FOV, and invalid dimensions.

The control probe also runs one case per process. In both x86 and x64 it
verifies that a command survives the moment its write time changes while the
runtime cannot read it: a writer holding `command.txt` exclusively for about
100 ms, an in-place writer that truncates and pauses before writing, and a
rename-over writer that still holds the renamed file with DELETE access, as
`os.replace` does briefly. The first two pin the write time with
`SetFileTime(-1)`, so it is the same during and after the hold: the state in
which the poller used to lose the command. Each case first checks that a stale
`command.txt` is ignored at boot, requires `xrsim.log` to show the poller met
the hold (a logged retry, or for the rename case the command applied while the
DELETE handle was still open), and ends with the command applied exactly once
and acknowledged in `ack.txt`.

The exit probe runs one case per process too, in x86 and x64, and its verdict is
the process exit code. `leak-instance` returns from `main` with a headless
instance live, and `leak-session` with a D3D11 instance and session live, so the
control thread, and in the second case the capture-encode thread, are running
at exit. Each first requires `xrsim.log` to show those threads started. Both
must exit 0. Before the `DllMain` fix, the threads' static destructors ended
every such host with 0xC0000409. Each leak case fails on a runtime that detaches
only the other thread. `destroy-unload` runs create, destroy and `FreeLibrary`
twice, as the OpenXR loader does around each instance. It requires the DLL to
leave the process each time, which proves its `FreeLibrary` detach ran, and to
load again cleanly.

## Current validated matrix

On the development host, both x86 and x64 passed:

- headless
- D3D10 private binding
- D3D11
- D3D12
- OpenGL Win32
- Vulkan

D3D9 compiles in both architectures and its runtime path is included in the
same probe. The development host's non-interactive graphics session did not
provide a D3D9 device, so that row reports a device skip rather than a pass.
Run `tools/test-backends.ps1` in an interactive desktop session on an older
D3D9-capable machine before treating that driver path as release-qualified.

## Manual application check

After the direct matrix passes, run an actual OpenXR application through
`run-with-xrsim.ps1`. Confirm that `state.json` reports:

- `runtime` equal to `xr-sim`
- the expected `graphics` backend
- a running session that reaches `FOCUSED`
- an advancing `frame` counter
- zero `errors`

This second stage tests the Khronos loader, manifest selection, and the
application's renderer integration rather than only the runtime DLL.

## Stereo acceptance is a three-leg measurement

No single instrument proves stereo correctness. Use all three legs, and state
where every image was captured:

| Leg | Measurement | What it can prove | Structural blind spot |
|---|---|---|---|
| 0: application-owned rate/event counter | fresh per-eye replays or equivalent eye-production events divided by draw/frame rate | both eye-production lanes are alive and paired | pixel content and the OpenXR values ultimately submitted |
| 1: upstream OpenXR trace (`xr-tape`) | submitted subimage identity, pose, FOV, display time, and layer contract | the application submitted distinct eye resources with coherent wire metadata | whether distinct resources contain correct or divergent pixels |
| 2: image comparison | calibrated left/right and temporal image statistics | content divergence, stale frames, black eyes, and per-eye effects | mono when captured after a compositor places one image at two eye poses |

Leg 0 comes first. Read only fresh log output from the current run, require a
positive denominator, and set a project-owned floor such as per-eye replay rate
being at least 80% of draw rate. xr-sim cannot manufacture this counter: it
must be emitted at the consuming mod's actual per-eye production boundary.

The image capture point is load-bearing. A post-compositor pair is not a mono
negative control: the compositor can present one source at two eye poses and
produce a normal-looking interocular delta. BioShock's deliberate mono control
measured a mean delta of 54.8—inside its normal scene band—while the per-eye
replay rate fell from 90 to 0 within five seconds. Therefore:

1. Calibrate image bands on a known-good build and representative scene.
2. Treat bands as scene-dependent evidence, never universal constants.
3. Disable the per-eye view drive deliberately and require leg 0 or the
   upstream submission-identity check to fail.
4. Inject a known content fault and require the image leg to fail.
5. Keep headset-only continuous effects in a separate headset acceptance leg;
   a clean wire trace and ordinary captures cannot clear them by construction.

A green image leg that stays green under the mono control is useful for content
comparison, but it is not a mono guard. This is the field form of a metric that
cannot fail the defect it was imagined to detect.

## Catalog contracts and client probes

`tools/test-catalog.ps1` maps every supported mod to the architecture and
renderer it presents to OpenXR. Its default run exercises all seven internal
contracts. `-External` additionally discovers and runs standalone probe
executables from the mod repositories without launching any game.

```powershell
.\tools\test-catalog.ps1
.\tools\test-catalog.ps1 -External -CatalogRoot 'D:\Dev Debug'
```

See [CATALOG.md](CATALOG.md) for the exact routes and the distinction between
client-probe and contract-level validation.

The 2026-08-30 development-host run passed all seven internal contracts plus
the available SomaVR, PreyVR, SS2VR, and DishonoredVR external client probes.
FarCry2VR, Sims4VR, and Swat4VR did not expose a standalone client executable
in their current repositories and therefore remain contract-level checks.
