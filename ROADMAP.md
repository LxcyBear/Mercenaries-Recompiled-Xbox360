# Mercenaries Recompiled — Xbox 360 Roadmap

> **Updated:** December 20, 2026  
> **Default branch:** `master`  
> **Active development branch:** `master` (phase branches merged December 20, 2026)  
> **Current focus:** Phase 6 — first game-rendered frame (guest Swap/Present); `NtReadFile` Event/APC streaming path

## Project goal

Run the supported retail original-Xbox release of *Mercenaries: Playground of Destruction* as a native Xbox 360 XEX by recompiling the translated x86 game code for Xenon PowerPC and replacing the surrounding Xbox/PC compatibility services with Xbox 360-native implementations.

No retail game data is distributed by this repository. Users must provide their own legally obtained game files/XBE.

## Phase status

| Phase | Status | Current result |
| --- | --- | --- |
| 0 — Foundation / audit | In progress | Portable-memory and source-audit work remains |
| 1 — Native XDK bootstrap | **Complete** | Real Xbox 360 XEX boots, logs, handles input, exits cleanly |
| 2 — Guest memory + retail XBE | **Complete** | Exact supported retail XBE, 64 MiB arena, sections/TLS/TIB/stack/kernel-data verified |
| 3 — PPC recompilation + guest ABI | **Complete** | Translated-code scale/ABI gates passed on hardware |
| 4 — Native platform/kernel layer | **Complete** | Retail startup executes through migrated Xenon service layer |
| 5 — Subsystem bring-up | **Complete** | Repeatability and Phase-6 handoff gates passed |
| 6 — Native Xenos graphics | **In progress — late bring-up** | Past the 6DQ/R13 MMIO frontier and the Nov 4 `0x0020EB00` blocker; retail camera/world/audio/x87/TLS functions recovered (V6c–V7E). Hardware reaches tick 62,777,809 with `fault=0`; no game pixels yet (`display_calls=0`). |
| 7 — Audio/movies/input/streaming integration | Groundwork started (not formal) | Seven consecutive real `locked.dsk` streaming reads with APC completion pass on hardware; XACT/DSOUND/APU init active; controller-input source staged |
| 8 — Gameplay/compatibility hardening | Not started | Playability, save/load, missions, stability |

## Latest progress — December 20, 2026

- All phase branches were merged into `master`; `master` is the only development branch.
- **V6c:** the Nov 4 `DIRECT_FRONTIER 0x0020EB00` was an exact original function entry with an existing translated body; integrated rather than stubbed.
- **V6e–V6l:** original retail camera, vector-transform, world and XACT audio closures restored from SHA-pinned sources; PC-only hooks removed.
- **V6m–V6o, V7I:** `locked.dsk` 256 KiB APC streaming reads went from two to **seven** consecutive hardware-passing reads with real IO_STATUS_BLOCK/APC delivery.
- **V6s–V7E:** missing x87 functions `0022FA9E` and `0022F9BC` recovered from the retail XBE; five-function `0022F5A7` batch (197 instructions) built for 64 TrueTUs.
- **V7P–V7X:** retail TLS getter/setter pair recovered with full FS/flags semantics and A/B-verified against the proven boot.
- **Current hardware boundary:** tick 62,777,809, `fault=0`, `NtReadFile` Event/APC form (kind 17, target `800000DB`); `display_calls=0`.
- **Now (source-only):** V7Y/V7Z rejected-APC-tuple characterization and K1R11 retail `NtReadFile` xref mapping, feeding one batch fix under the [batch-first, hardware-last policy](ports/mercenaries/xbox360/integration_map/k1/BATCH_FIRST_HARDWARE_LAST_POLICY.md).

## Phase 6 — current hardware truth

The graphics path has moved from speculative initialization debugging into the real Xbox GPU command path.

### Proven milestones

- Native Xbox 360 D3D/Xenos device, backbuffer and presentation work on real hardware.
- Retail title heap supports the large graphics-side allocation.
- Retail contiguous graphics claims are hardware-proven:
  - 23,592,960 bytes at guest `0x02880000`
  - 2,457,600 bytes at guest `0x02628000`, 16 KiB aligned
- Exact retail D3D frontier `0x00292586` executes.
- The long translated D3D spin was traced to `sub_00292271`.
- Retail D3D static-state relationship is proven:
  - base `0x00299380`
  - child object `+0x1C28 = 0x0029AFA8`
  - constructor helper `sub_00291F31` initializes child[0] to NV2A BAR0 `0xFD000000`
- **Phase 6BD — hardware PASS:** restoring only that proven BAR0 field immediately produced READ8 `0xFD003214`. The reserved diagnostic display turned **purple**, proving the first genuine guest NV2A MMIO boundary.
- **Phase 6BE — hardware PASS:** the PFIFO idle/quiescence loop was answered with the maintained backend semantics:
  - `FD003214 -> 0x10` — CACHE1 status LOW_MARK
  - `FD002400 -> 0x10` — runout status LOW_MARK
  - `FD003220 -> 0x00` — DMA pusher idle/state clear
  - zero clear of `FD003220` accepted
- After the PFIFO wait completed, translated execution advanced through `002922BE -> 002922D9 -> 0029259D -> 00292610 -> 0029528C`.
- **Phase 6BF — hardware PASS:** `FD400700` was bridged twice with backend-equivalent zero. Retail D3D then allocated 1,228,800 bytes at `0x024FC000` and advanced to WRITE32 `0xFD100254`.\n- **Phase 6BG — hardware PASS:** `FD100254` (PFB tile #1 LIMIT) accepted `0x02627FFF`, and `FD100258` (tile #1 PITCH) accepted `0x00000A00`.
- **Phase 6BH — hardware PASS:** PGRAPH writes `FD400914=02627FFF`, `FD400918=00000A00`, and `FD400910=024FC003` all crossed; execution advanced to PFB tile #1 BASE at `FD100250`.
- **Phase 6BI — hardware PASS:** PFB tile #1 BASE `FD100250=024FC003` crossed and read back correctly; PGRAPH `0910/0918/0914` readbacks matched their shadowed values.
- **Phase 6BJ — hardware PASS:** PFB ZCOMP tile #1 `FD100304=84000000` crossed, mirrored through PGRAPH `FD400984`, and both readbacks returned `84000000`.
- **Phase 6BK — hardware PASS / major frontier transition:** the later PFIFO `FD003220=0` clear completed; retail D3D root `00290895` PASS, internal D3D device PASS, D3D sync checkpoints=9, and the 640×480 D3D device summary populated.
- **Phase 6BL — hardware PASS:** the translated closure rooted at `0028B180` entered successfully and advanced execution to clean `DIRECT_FRONTIER 00290970` with `fault=0`.
- **Phase 6BM — hardware PASS / XGRPH transition:** translated root `00290970` entered; execution advanced to clean `DIRECT_FRONTIER 0029C8BE` with `fault=0`.
- **Phase 6BN — hardware PASS / return to title `.text`:** XGRPH root `0029C8BE` entered six times and execution advanced to clean `DIRECT_FRONTIER 00209810` with `fault=0`.
- **Phase 6BO — hardware root-entry PASS / kernel-frame frontier:** exact translated root `00209810` entered once, then ordinal-289 `RtlInitAnsiString` stopped on caller context `0023A3CE` with 16-byte saved-ESP delta vs canonical 12 and `fault=0`.
- **Phase 6BP — hardware PASS / PBL phase-1 progress:** the `0023A3CE` `RtlInitAnsiString` frame repair succeeded; `d:\\xesrb.tga` and `d:\\` opened successfully; PBL checkpoint phase 1 fired; next boundary is ordinal-218 `NtQueryVolumeInformationFile` with 28-byte delta vs canonical 24 and `fault=0`.
- **Phase 6BQ — hardware PASS / PBL phase-2 progress:** the `0023A3CE` ordinal-218 `NtQueryVolumeInformationFile` 28→24-byte repair passed after canonical class-3 validation. The native volume query completed; two class-34 `NtQueryInformationFile` queries on `game:\\xesrb.tga` succeeded; the maintained PBL checkpoint reached `calls=2 phase1=1 phase2=1`; and execution advanced to clean `DIRECT_FRONTIER 0x00209A70` with `fault=0`.
- **Phase 6BR — hardware PASS / post-PBL title progress:** exact generated root `00209A70` entered once and execution continued through `00209A7C/85/8C` into the `00229Fxx` title path. The PBL observer advanced to `calls=3`, retaining live file handle `0x48000001`. The next boundary is `ICALL_SAFE target=0x800000E2` (ordinal 226 `NtSetInformationFile`) with a canonical 24-byte frame and `fault=0`.
- **Phase 6BS — hardware PASS / complete `xesrb.tga` consumption:** ordinal-226 `NtSetInformationFile` class-14 seeks succeeded three times. The game then read 786,432 bytes and the final 44 bytes from `game:\\xesrb.tga`, exactly matching its 786,476-byte EOF, proving complete retail asset-file consumption. Execution re-entered XGRPH, PBL advanced to `calls=4`, and the next boundary is `ICALL_SAFE target=0x80000063` (ordinal 99 `KeDelayExecutionThread`) with canonical 16-byte frame and `fault=0`.
- **Phase 6BT — hardware PASS / relative wait continuation:** the live ordinal-99 `KeDelayExecutionThread` frame was canonical (`wait_mode=1`, `alertable=0`) with interval `FFFFFFFFFFE17B80`; the existing Phase-4B conversion executed it as a 200 ms relative wait successfully. The next clean boundary is `ICALL_SAFE target=0x800000F6` (ordinal 246 `ObReferenceObjectByHandle`) with canonical 16-byte frame and `fault=0`.
- **Phase 6BU — hardware diagnostic PASS / file-object identity proven:** ordinal-246 `ObReferenceObjectByHandle` exposed `handle=48000001`, `native_resolved=1`, `path=game:\\xesrb.tga`, `object_type=80000047`, `ReturnedObject*=008BF928`; ordinal 71 `0x80000047` is `IoFileObjectType`. The stage intentionally synthesized no guest object pointer and stopped cleanly at the same fault-free boundary.
- **Phase 6BV — hardware PASS / FILE_OBJECT dereference hypothesis disproven:** the exact proven `IoFileObjectType` + tagged-file-handle call returned diagnostic sentinel `0x04000000` successfully. Retail did not access that unmapped pointer before the next boundary; instead execution advanced cleanly to `ICALL_SAFE target=0x80000081`, ordinal 129 `KeRaiseIrqlToDpcLevel@0`, with canonical 4-byte frame and `fault=0`. No `FILE_OBJECT` shim is justified yet.
- **Phase 6BW — hardware PASS / guest IRQL continuation:** ordinal-129 `KeRaiseIrqlToDpcLevel@0` received the canonical 4-byte return-slot-only frame and advanced maintained guest IRQL from `0` to `DISPATCH_LEVEL=2` exactly once without changing real Xenon processor IRQL. The very next checked operation is READ32 `0x8000018D`, producing `GUEST_FAULT` at retail path `0022AC56 -> 0022AC78 -> 0022AC89 -> 0022AC8F`. The exact 111-import audit contains no ordinal `0x18D/397`; because the address lies inside the deliberately fenced `0x80000000..0x80000FFF` low-KSEG ambiguity page, the fence remains intact pending origin proof.
- **Phase 6BX — hardware PASS / low-KSEG false lead closed:** all four origin probes fired. At `0022AC8F`, EDX was still `00406298` before the translated instruction `edx = GUEST_READ32(0x2DBDBC)`; the immediate boundary then showed `EDX=8000018D` and READ32 `8000018D`. Phase-4A identifies slot 55 / `002DBDBC` as ordinal 357 `IdexChannelObject`, a DATA export. Therefore the fault is a missing pointer-valued data-import relocation, not a reason to relax the low-KSEG fence.
- **Phase 6BY — hardware PASS / IdexChannelObject relocation crossed:** the raw retail token `80000165` at thunk slot `002DBDBC` was relocated to guest `0087E0A0`, and the old `READ32 8000018D` boundary disappeared. Retail then accessed `0087E0C8 = IdexChannelObject + 0x28`, matching Xbox `IDE_CHANNEL_OBJECT.DeviceQueue.DeviceListHead`. Because the temporary object was zeroed there, the queue walk later reached `READ32 FFFFFFFF`; execution nevertheless advanced through `0022AC9E/0022ACA1/0022ACD1`. The console surface changed from blue to orange during this run; treat that as a diagnostic presentation-state change, not yet as game pixels.
- **Phase 6BZ onward — hardware progression:** the DeviceQueue structure issue was crossed and subsequent hardware-driven work continued through D3D/XGRPH, XACT/DSOUND/APU and VP setup while retaining the strict MMIO safety fences.
- **Phase 6DQ ROCKET — build/hardware PASS:** the static pack reached 13,516 total translated members (357 new support-clean functions in the R11 build) across 54 generated shards. On hardware, VP FREE `FE820010 -> 00000080` passed and eight VP writes were journaled/continued, starting at former frontier `FE8202A4`.
- **Phase 6DQ R12 — hardware PASS / new exact frontier:** exact `READ32 FEC0012C` returned `00000000` through the narrow IOAPIC bridge. One translated tick later, retail issued `WRITE32 FEC0012C`, which remained hard-fenced and became the new boundary at tick `26,712,265`.
- **Phase 6DQ R13 — PREPARED:** model only the observed matching `WRITE32 FEC0012C` as an IOAPIC no-op and journal it. Every unrelated FEC/MMIO access remains hard-fenced.

### Earlier step — Phase 6DQ R13 (October 26, since crossed)

Phase 6 is now clearly **more complete than incomplete**. The internal planning estimate is roughly **75–80% through bring-up**, but this is intentionally not a formal completion score: the phase still exits only when a repeatable game-generated frame, functional title/menu graphics, a reproducible 3D scene and maintained GPU synchronization are proven on hardware.

The latest R12 hardware run did not reveal a broad regression. Instead, it proved a tightly bounded IOAPIC transaction: `READ32 FEC0012C` returned modeled zero successfully, immediately followed one translated tick later by `WRITE32 FEC0012C`. R13 therefore completes only that exact observed read/write pair; it does not relax the rest of the FEC/MMIO fence.

The surrounding subsystem state is substantially stronger than earlier Phase 6:
- native Xenos is alive and a 640×480 guest D3D device is published;
- PFIFO/PGRAPH/PFB tile and ZCOMP initialization paths are hardware-proven;
- D3D and XGRPH frontiers execute repeatedly;
- XACT and DSOUND/APU initialization are active, including DSP/VP programming;
- the ROCKET pack can carry 13,516 translated members and has already sustained roughly 760k indirect dispatches in a hardware run.

The remaining visible gap is presentation. The latest cleanup still reports `display_calls=0`, `framebuffer=00000000`, and no present/pixel-root entries, so the orange screen remains a diagnostic Xenos surface rather than Mercenaries-generated pixels. Audio initialization is further along than display presentation, but audible playback is not yet claimed.

R13's goal is to cross the complete `FEC0012C` transaction and expose the next genuinely unsupported operation. If the next boundary is not immediate, the broad translated closure is already in place to make a substantially larger hardware jump.

## Next major graphics milestones

1. ~~Cross the exact `FEC0012C` READ32/WRITE32 pair~~ and the `0x0020EB00` direct frontier — **done**.
2. Support the `NtReadFile` Event/APC form (`800000DB`) with exact retail semantics as one batch fix.
3. Capture and classify the next NV2A register or command-stream access.
4. Route proven PFIFO/PFB/PGRAPH behavior into the maintained NV2A/Xenos translation layer.
5. Reach pushbuffer/resource/surface setup.
6. Produce the first **Mercenaries-generated pixels**.
7. Produce a recognizable title/loading/menu frame.
8. Correct textures, shaders, depth, blending, synchronization and presentation.
9. Reach a repeatable rendered 3D scene.

The first pixels may be incomplete or visually corrupted; they still count as a major milestone if they are generated by the retail game path rather than the native diagnostic surface.

## Visual diagnostics

- Native color-cycle output proves the Xbox 360 presentation path only.
- **Purple is now hardware-proven to mean the translated retail path reached a genuine NV2A MMIO boundary.**
- Purple is **not** itself a game-rendered frame.

## Longer-term graphics strategy

Once individual MMIO bridges stop being the efficient path, use the accepted oracle workflow:

1. Trace the corresponding retail path on PC/xemu beyond the current frontier.
2. Capture relevant guest RAM + NV2A/pushbuffer state.
3. Replay/classify that traffic on Xbox 360.
4. Translate supported render state/methods to Xenos.
5. Maintain a typed, hash-keyed shader translation table where required.

## Exit criteria for Phase 6

Phase 6 is complete only when all of the following are true:

- A repeatable game-generated frame appears on real Xbox 360 hardware.
- Title/menu graphics are functional.
- At least one reproducible 3D scene renders through the native Xenos path.
- GPU synchronization no longer depends on diagnostic one-off shims.
- Required NV2A/PFIFO/PGRAPH behavior is represented by maintained translation/backend code.
- The result is reproducible from a clean documented build using user-supplied retail assets.

## Distribution rule

This repository must not contain the retail XBE, game assets, extracted copyrighted game files, XDK redistributables, or other proprietary Microsoft/game content. The port code and tooling are intended to operate on files supplied separately by the user.
