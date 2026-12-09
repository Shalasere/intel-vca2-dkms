# VCA2 software stack: improvement plan (revision 2)

Status: plan only, nothing started. Revision 2, 2026-12-08, after a three-step
review (supporting-evidence round, independent attack round, mediation) scoped
to the five claims revision 1 stood on. Revision 1 proposed a staged rewrite;
the review changed the default to "fix the working stack first, rewrite only
behind a review gate".

## Goal

A maintainable host and node stack for the Intel VCA2 (VCA1585LMV) that
survives kernel upgrades, works on hosts where CPU reads through the bridge do
not complete (compono), and lets nodes run a current distribution.

## Fixed points

- Node BIOS 0ACIE203: scratchpad boot protocol (LBP, uses all 8 scratchpads)
  and the block-I/O wire format (version 0x04; READ/WRITE/SYNC only).
- PLX PEX8749/8717 behaviour, card EEPROM, GPIO power/reset lines.
- compono: host CPU may write node memory but not read it; DMA engine and
  BAR0 registers work both ways.

## Review verdicts

| Claim in revision 1 | Verdict | Why |
|---|---|---|
| Mainline NTB framework for networking | Undecidable without experiment, and the experiment is large | Access pattern fits compono (each side writes the peer, reads only itself). But: no upstream PLX NT driver, Debian 13 builds neither NTB nor PLX DMA, and scratchpads and the address table are shared with LBP and block-I/O. "1-2 day spike" was wrong. |
| Delete the forked virtio | Not worth it as its own goal | The fork adds private feature bits (ring bit 30, net bit 24) used by host, node and vendor userspace; Debian exports no vringh. It can only go away if NTB succeeds. |
| DMA engine timeout/abort/reset | Software safeguards feasible; abort/reset undecidable without experiment | ABORT bits are defined but never used; vendor code says a stuck engine needs a PLX reset. Found a real bug: after a timed-out engine read our bounce buffer is reused while the copy may still be in flight. |
| Block backend on async file I/O | Feasible, but shrink it | The bottleneck by reading is one engine copy per 32-byte ring entry, which async file I/O does not touch. Backend also ignores short reads/writes. |
| Modern node kernel | Feasible, move it first | The repo already has a node-side DKMS package (`NODE_DKMS.md`); i915 knows the GPU (0x193A); the IOMMU alias quirk is upstream. Runtime on the card is untested. |

Spot-checked by the session lead: `BLOCKIO_FORCE_DMA_SYNC` defined
(`vcablk_bcknd_disk.c:44`); ABORT bits unused and "dma hang" comment
(`plx_dma.h:68,77`, `plx_dma.c:691-697`); no terminate callback; Debian 6.12
config has `CONFIG_NTB` and `CONFIG_PLX_DMA` unset and exports no
`vringh_`/`ntb_register` symbols; private feature bits 30 and 24; node DKMS
documented in `README.md:110`.

Corrections to the review itself:
- The attack round said data DMA is already asynchronous; wrong for this tree
  (the sync define is on).
- The mediator said the host tree builds on 6.19; it does not (`plx_boot.c`
  uses `map_page`, removed there). Fixing that belongs in stage 0.
- Upstream `ntb_transport` behaviour is taken from the two rounds agreeing
  independently, not checked line by line.

## Stages

| # | Title | Scope | Size | Depends on |
|---|---|---|---|---|
| 0 | Baseline and safety | Scripted smoke test for nodes 0-2; iperf and fio numbers; guard the debugfs files that can oops; thermal cut-off script; node 0 memory test; `remote_read=cpu` regression; fix the 6.19 build | Small | - |
| 1 | Debian 13 on a node | Build the existing node DKMS for a Debian 13 kernel, image builder, boot node 1, i915/VA-API check. Intel images kept as the known-good reference | Medium | 0 |
| 2 | DMA safety | 2a: quarantine the bounce buffer after a timeout, check address-table coverage before submit, propagate errors. 2b: ABORT experiment; add terminate support only if it recovers the channel | Small-medium | 0 |
| 3 | Block backend fixes | Read ring entries in batches, propagate short read/write errors, fix the ring-full path, then measure with async data DMA. Convert to async file I/O only if fio shows file I/O is the limit | Small | 0, 2 |
| 4 | Reloadable teardown | Unload and reload the host modules without a compono reboot | Medium | 0 |
| 5 | Light management layer | Per-node systemd units and a thermal guard on top of existing vcactl; ioctls stay | Small | 4 |
| 6 | Review gate | Decide from recorded pain whether 7 or 8 is justified | Tiny | 1-5 |
| 7 | Optional: core driver consolidation | Explicit LBP state table, single node-memory API, remove private buses; ioctl compatibility kept | Large | 6 |
| 8 | Optional: NTB transport | PLX NT hardware driver on both sides, NTB modules built out of tree, scratchpad and address-table sharing with LBP and block-I/O | Large | 6, 1 |

Stages 1, 2 and 4 are independent after 0.

Dropped from revision 1: the stock-virtio fallback transport; separate DMA
queues (until starvation is measured); "proper flush/barrier" (the wire has no
such commands); replacing vcactl/vcactld outright; dropping Intel's images.

## Settled by evidence

- `ntb_transport` reads only local memory and writes only to the peer.
- Debian 13 has no NTB, no in-tree PLX DMA and no vringh exports.
- The virtio fork has private feature bits used on both sides.
- The engine has one channel per function, no terminate callback, completion
  timeout disabled; a timed-out read leaves a live descriptor.
- Ring entries are read one engine copy at a time.
- Block wire has no FUA or discard; version fixed at 0x04.
- GPU 0x193A is in upstream i915; the alias quirk is upstream.

## Only hardware can settle (cheapest experiment)

| Question | Experiment | Cost |
|---|---|---|
| Does ABORT recover a hung engine channel? | Hold one node in reset, issue one engine read to it, write ABORT, watch the status bits, retry on another node | Half a day; one compono reboot if it fails |
| Does the node BIOS boot Debian 13 with the node DKMS? | Build one image, boot node 1, check disk handover and network | 1-2 days |
| Does stock i915 give hardware encode on the P580? | `vainfo` and one VA-API H.264 encode | An hour once it boots (HEVC encode needs the non-free media driver) |
| Is async data DMA safe and faster? | fio in a node with the sync define on, then off | Needs stage 0 numbers |
| NTB feasibility | Needs most of the hardware driver written first | Deferred to stage 8 |
| Node 0 intermittent stall | Memory test, default vs `nokaslr` | Under an hour |

## Decisions still open

1. Node OS target (proposed: Debian 13).
2. Where the repo lives and whether it is ever published.
3. Whether to keep investigating the Z370 read problem (proposed: no; the
   engine path is permanent). Latest finding: the node's reply is rejected at
   the node-facing side of the bridge, not at the root port.

Review reports (session scratchpad, not durable):
`/tmp/claude-0/-root/27941c87-44eb-4e68-a425-22092f0ea38f/scratchpad/{round1,round2,mediation}.md`

## Status and close-out (2026-12-08)

Stages 0-5 are done, deployed on compono and tested on the card. Branch
`engine-reads`, local only.

| Stage | State | Evidence |
|---|---|---|
| 0 baseline, safety | done | `tools/vca-smoke.sh`, thermal guard installed |
| 1 Debian 13 node | done | `debian13-node-r2.vcad` boots on nodes 0, 1, 2; h264_vaapi bitrate mode works with `i915.enable_guc=2` |
| 2 DMA safety | done | timeout -> quarantine -> clean failure seen for real; hung engine recovered by reset + reload |
| 3 block backend | done | 1 GiB verify, read ~740 MB/s; backing-file write error reaches the node as an I/O error |
| 4 reloadable teardown | done | reload with nodes off / in BIOS, per-endpoint unbind, reload during a button hold, `boot_power_on=1` then unload at once: all clean |
| 5 management layer | done | `vcactld.service`, `vca-node@N`, settle at boot, one-node rule, thermal hand-off, failed-start and timeout cleanup |
| 6 review gate | held, below | |
| 7 core consolidation | not started, not recommended | |
| 8 NTB networking | not started, not recommended | |

### Stage 6 gate

- **Stage 7 (consolidate the forked virtio/vringh core):** no. It changes no
  behaviour, the review found deleting the fork not worth it on its own, and
  it would touch the wire format that Intel's node image depends on.
- **Stage 8 (standard NTB networking):** no. Debian's kernel has `CONFIG_NTB`
  and `CONFIG_PLX_DMA` unset, there is no upstream PLX NT driver, the boot
  protocol uses all eight scratchpads, and the current path already gives
  ~9.6 / 5.3 Gbit/s. It would be a new driver, not an improvement to this one.

Either can be reopened; nothing done so far blocks them.

### Known and left

- Root cause of the lost CPU read completions on this board: **found and
  fixed 2026-12-09**, see "CPU read root cause" below.
- Node 0 intermittent boot stalls seen early on: cause unknown, not seen in
  the last ~15 boots.
- `vca_csm` ioctl vs. remove race (audit F11 / review item 3): needs a
  per-device rundown; only reachable by unbinding with the device file open.
- `plx_card_reset` takes its sibling `node` without a reference (review item
  4); narrow window during rmmod with a reset thread live.
- Reload with a node OS running: not tried, expected unsafe (disks vanish
  under the node). `vca-reload.sh` refuses it.
- Completion-ring backlog (ring full): unit-tested only
  (`tools/tests/vcablk_batch_test.c`), not forced on hardware.
- Intel's `WARN_ONCE("SYNC not fully implemented for ASYNC DMA")` fires on the
  first flush from a Debian node; the flush is still executed.
- Auto power-on after AC loss: BIOS option set and verified by readback, not
  by pulling the plug.

### Decisions still the owner's

Publishing the branch, default node OS in `/etc/vca/nodeN.conf` (currently the
Intel images), pinning compono's address.

### CPU read root cause (2026-12-09)

The card's EEPROM (read out with `vca-debug/eepdump`, stock Intel release 2.11
image) enables entry 0 of the NT virtual-side requester ID table for 00:00.
The driver writes its own entries for the root complex and root port to
entries 16 and 17. This board's CPU requests carry requester ID 00:00, so they
match entry 0 first. The bridge then sends the request to the node with
requester ID `<NT link bus>:<entry index>.<function>`, which for entry 0 and
function 0 is the NT link endpoint's own address (the node's IOMMU log shows
`Request device [01:00.0]`). The completion comes back to that address and is
dropped on the link side (Advisory Non-Fatal, nothing in the uncorrectable
status), so the host read times out after 48 ms and returns all ones. Writes
need no completion and the DMA engine matches entry 18, which is why both
always worked.

Measured with node 0 in BIOS: host entry in slot 0 -> `ffffffff` after 48 ms;
the same entry in slot 1 or 2 only -> correct data at once.

Fix: `plx_rid_lut_fix_slot0()` disables entry 0 when it duplicates a driver
entry. The switch re-applies its EEPROM records when a node powers up or
resets, so the fix runs at probe, before the read self-test and before each
CPU read of peer memory (one local register read when there is nothing to
do). `rid_lut_skip_slot0=0` turns it off.

Result on compono: the self-test now selects CPU reads on all three nodes, and
a node warm reboot is handled (entry 0 is disabled again). Disk reads are
slower with CPU reads than with the engine (about 260 against 475 MB/s, 1 GiB
direct read, node 0), because the ring is read word by word across the bridge,
so compono sets `remote_read=dma` in `/etc/modprobe.d/vca2-power.conf`. The
engine path is now a choice, not a workaround.

