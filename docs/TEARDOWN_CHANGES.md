# VCA2 host stack: unload/reload safety changes (stage 4)

Branch `stage4-teardown`, on top of `aaf633a` (audit: `docs/TEARDOWN_AUDIT.md`).
Development only: everything here was build-verified, **nothing was run on hardware**.
Paths are relative to `modules/vca/` unless they start with `tools/` or `docs/`.
Line numbers are for this branch's tip.

## 1. Commits

| Commit | Summary |
|---|---|
| `9eda56e` | plx87xx: add `boot_power_on` parameter to skip the first-boot power cycle (item A) |
| `bd9ab75` | plx87xx: probe-unwind leaks and teardown NULL deref (F4 F6 F7 F14 F15) |
| `1b94825` | plx87xx: host remove mirrors probe; stop first-boot manager (F1 F5 F8 F16 F17) |
| `980adb5` | vca_mgr: track power/reset ioctl threads, wait for them in remove (F2) |
| `e0799a7` | vop: join the vinit thread and its workers in common_dev_stop (F3) |
| `4a61192` | vcablk_bckend: flush the ftb work before closing the dev page / destroying disks (F12) |
| `1cc02b8` | plx87xx_dma: keep the ring of an engine that did not stop; clean up on remove (F9 F10) |
| `49f2d82` | vca: open device files pin plx87xx; csm/mgr refuse work after remove (F11 F18 F19) |
| `b9f5f7f` | tools: add `vca-reload.sh` |
| (this file) | docs: TEARDOWN_CHANGES.md |

## 2. Module parameter `plx87xx boot_power_on`

`bool`, default `1`, read-only at runtime (`/sys/module/plx87xx/parameters/boot_power_on`).

* `1` (default, unchanged behaviour): on a MonteVista (VCA2) card the first-boot manager thread
  holds (5.2 s) then presses (0.2 s) each node's power button and waits up to 60 s for the link,
  up to three times. Power/reset requests are refused while it runs.
* `0`: the GPIO defaults are still programmed (`plx_init_vca_g2_gpios`), but no thread is started
  and node power is left alone. `first_time_boot_mgr` stays false, so `vcactl pwrbtn-short`,
  `pwrbtn-long` and `reset` are accepted at once. Node state (`/sys/class/vca/vca0N/state`, which
  reads the node-owned SPAD) is reported as before for nodes that are off or up.
* ValleyVista (VCA1) cards: unaffected (still reset at load).
* Code: `plx87xx/plx_main.c:65` (definition and comment), probe at `:1132`. README section
  "Node power at load".

## 3. Audit items

Status: FIXED / ALREADY-OK / NOT-CONFIRMED / DEFERRED. Every FIXED item was first confirmed against
the code; the audit's line numbers were still accurate apart from `plx_remote.c` (rewritten by the
stage 2a merge).

| Item | Status | Where / notes |
|---|---|---|
| F1 first-boot manager | FIXED | `plx87xx/plx_main.c:950` `plx_stop_first_boot_mgr`, `:968` `plx_stop_card_boot_mgrs` (removing cpu0 also stops the siblings, which press through cpu0), thread tracked with a task reference, `kthread_should_stop()` between presses and in the 60 s link wait; stopped first in remove (`:1227`) and in the probe unwind (U4). A press in progress finishes (<= 5.2 s); a node stopped after the hold is left off. Plus the parameter (item A). |
| F2 vca_mgr threads | FIXED | `vca_mgr/vca_mgr_main.c:108` (`vca_mgr_run_thread`: count + device ref + module ref, `module_put_and_kthread_exit`), `:386` remove: misc_deregister, `dying` under `ioctrl_mutex` (also fixes M3), complete_all as before, then wait for the threads (logs every 10 s). |
| F3 vop vinit | FIXED | `vop/vop_common.c:1343` vinit exits via `kthread_complete_and_exit(&init_done)`; `:1390` stop always waits for it, then for vrd/vdm/vsd if started; STARTING->WORK by `cmpxchg` (`:1329`) and stop by `xchg`, so vinit cannot overwrite STOP; worker joins non-interruptible (V2); V3 fixed in `kthread_run_on_node`. |
| F4 NULL ctx under lbp_lock | FIXED | `plx87xx/plx_lbp.c:70` |
| F5 remove order | FIXED (partly DEFERRED) | `plx87xx/plx_main.c:1227` `plx_remove_host()` (host only; the card-side path is untouched): boot managers, symlink, clients (vca_mgr, vca_mgr_extd, csm, blockio: new order in `plx_unregister_device` `:419`), debugfs, LBP + plx_contexts, dp address cleared + read-back, IRQ masked and freed, bounce buffer, DMA channel, A-LUT entries + control cleared, ALM freed, dp freed, unmap. `plx_dp_uninit` (`:147`) clears the SPAD before the free (U5, also on the probe error path). **DEFERRED:** writing `E5_NOT_READY` at unload, disabling the peer (link-side) A-LUT, and not freeing `dp` while a node OS may be up: all change what a node BIOS/OS sees and cannot be judged without hardware (audit 6.1/6.2). |
| F6 stale plx_contexts on LBP failure | FIXED | `plx87xx/plx_main.c:1109` |
| F7 ALM + pci_dev leaks in probe | FIXED | `plx87xx/plx_main.c:607` (`pci_dev_put`), `:1197` (`plx_hw_deinit` on the unwind, guarded by `hw_inited`). U8 (A-LUT left enabled if `plx_alm_init` fails) not changed: minor. |
| F8 bounce buffer | FIXED + ALREADY-OK | Quarantine/leak after a failed copy and fail-fast after a timeout were already in place (stage 2a). Added: `plx_remote_exit` under `remote_lock` (`plx87xx/plx_remote.c:315`), reader re-checks `remote_buf` under the lock (`:257`). |
| F9 DMA ring freed while engine active | FIXED | `plx87xx_dma/plx_dma.c:144-173` (pause result returned, `msleep`), `:421` ring leaked with `dev_crit` if not paused or `dma_hang`; `:768` affinity hint cleared before `devm_free_irq` (D6). |
| F10 dma debugfs / probe error | FIXED (D4 DEFERRED) | `plx87xx_dma/plx_dma.c:873` per-device debugfs removed in remove (D5); `plx87xx_dma/plx_pci.c:132` probe error undoes `plx_dma_probe` (D7). D4 (sysfs unbind of plx87xx_dma while plx87xx holds the channel) needs `device_release` + refcounting: DEFERRED, do not unbind it by hand. |
| F11 open files across removal | FIXED (module refs) / DEFERRED (rundown) | New `include/vca_hw_owner.h`: open() pins the module of the parent device's driver (plx87xx), release() drops it: `vca_csm/vca_csm_main.c:320`, `vca_mgr/vca_mgr_main.c:41`, `vca_mgr_extd/vca_mgr_extd_main.c:37`, `vop/vop_vringh.c:1135`, `blockio/vcablk_bcknd/vcablk_bcknd.c:69`; `/proc/vca_os_reboot` pins plx87xx itself (`plx87xx/plx_procfs.c:54`). So `rmmod plx87xx` returns EBUSY while vcactl/vcactld has any of them open. csm and vca_mgr files also hold a device reference and check a `dying` flag. **DEFERRED:** a per-device rwsem/kref rundown that drains ioctls already in flight when a device is *unbound through sysfs* (C1, V5, V6, B2 after unbind). Not on the planned path (daemon stopped, files closed, plain rmmod). |
| F12 blockio work flush | FIXED | `blockio/vcablk_bcknd/vcablk_bcknd.c:879` (free IRQ, flush work, then close dev page), `:922` destroy loop under `bdev->lock`, `:1002` misc_deregister first. |
| F13 DMA in flight when vop/blockio buffers are freed | NOT-CONFIRMED / DEFERRED | SUSPECTED in the audit; needs a plx87xx_dma export (`cleanup_lock` or a terminate) and traffic at teardown to test. Not reachable with nodes off. |
| F14 callback release / intx error | FIXED | `plx87xx/plx_intr.c:261` (`continue`, names freed), `:359` (free IRQ + hint when the affinity hint fails, U6). |
| F15 init returns 1 | FIXED | `plx87xx/plx_main.c:1324` (`-ENOMEM`) |
| F16 stale A-LUT entries at probe | FIXED | `plx87xx/plx_hw.c:504`, host side only (node side left as it was). |
| F17 plx_stop re-arms blockio during remove | FIXED | `plx87xx/plx_hw_ops_vca_csm.c:126`. Keyed on a new `xdev->removing` flag rather than `force`: `force == false` is also what an `rmmod vca_csm` alone passes, and that path must keep re-arming or blockio loses its IRQ after `modprobe vca_csm`. |
| F18 bogus cdev on minor mismatch | FIXED | `vca_csm/vca_csm_main.c:320` (`-ENODEV`) |
| F19 CSM_START racing remove | FIXED | `vca_csm/vca_csm_main.c:63` and `:436` (`dying` under `vca_csm_mutex`). |
| F20 deferred-handshake thread | DEFERRED | Not reachable on VCA2 (MV is `VCA_PRODUCTION`); the code is card-side (link_side) and a global; fixing it touches node behaviour. |

Other audit observations: B4 (closing disks after a node was powered off can wedge the DMA
engine before unload) is not a teardown fix and is unchanged: do not close blockio disks of a
dead node with `remote_read=dma`. D8 (debug-only debugfs submits) and V4 (SUSPECTED) unchanged.
`plx_shutdown` no longer calls the whole remove on the host: see section 9.

### Node-side (shared code) notes

Shared files built for both roles: `plx87xx/*`, `plx87xx_dma/*`, `vop/*`, `blockio/*`, `bus/*`.
Host-only behaviour is guarded by `!xdev->link_side` (new `plx_remove_host`, F16 clear, F17
`removing`). The following fixes also apply on the node, because they only remove leaks, bad
pointers or unjoined threads: F4, F6/F7 unwind (F6 only on host paths), F14, F15, F8 lock, F3 (vop
virtio devices on the node get the same joins), F9/F10 (plx87xx_dma), `/proc/vca_os_reboot`
module pin. Structure layouts changed (`plx_device`, `vca_mgr_device`, `vca_mgr_extd_device`,
`vca_csm_device`, `vop_dev_common`, `vop_card_virtio_dev`): all modules must be rebuilt and
reloaded together, as the package always does. No ioctl numbers, wire formats or sysfs names
changed.

## 4. Requirements checklist (unload with nodes off)

* Every kthread/work/timer/IRQ thread stopped or flushed before its data/code goes: first-boot
  manager (kthread_stop), vca_mgr ioctl threads (counted, module ref), vop vinit + workers
  (completions, `kthread_complete_and_exit`), blockio `work_ftb` (flushed after its IRQ callback),
  blockio disk threads (already `kthread_stop`ped), plx87xx doorbell IRQ (`free_irq` after the
  callbacks' users), plx87xx_dma IRQ (devm, after unregister). No timers in these modules.
* `plx_remove` mirrors probe on the host (section 3, F5).
* Device-page address withdrawn and flushed before the page is freed (remove and probe unwind).
* Doorbells masked (`plx_disable_interrupts`) and the IRQ freed before callback data is freed.
* DMA channel released after vop, blockio and the bounce buffer are gone.
* Waits on a powered-off peer: all bounded (vop "node not responding" ~4 s per virtio device,
  blockio frontend handshakes skipped once the dev page is closed and 5 s otherwise, LBP
  operations have their own timeouts). The new waits are on local threads only: first-boot
  manager (<= 5.2 s), vca_mgr threads (logged every 10 s), vop workers (poll every 100-500 ms).
* File users pin plx87xx: `rmmod plx87xx` returns EBUSY instead of freeing code in use.

## 5. Reload script: `tools/vca-reload.sh`

```
vca-reload.sh [--allow-bios] [--unload-only|--load-only] [--ko-dir DIR] [--no-start] [-n] [NAME=VALUE ...]
```

1. Prints node states; refuses while a `vca-node@N` unit is active (stage 5,
   `docs/NODE_UNITS.md`); refuses unless every `/sys/class/vca/vca0*/state` is `power_off`
   (`--allow-bios`: also `bios_up`/`bios_down`/`bios_ready`). Refuses if the stack is loaded but
   no state file exists.
2. Stops `vca-thermal.timer`/`.service`, waits up to 20 s for any `vcactl`, stops `vcactld`
   (TERM, 15 s, then KILL).
3. Refuses if `/dev/vca[0-9]*`, `/dev/vca_mgr*`, `/dev/vca_blk_bcknd*`, `/dev/vop_virtio*` or
   `/proc/vca_os_reboot` is open (`fuser`, else a `/proc/*/fd` scan; prints pid + cmdline), or if
   `/sys/module/plx87xx/refcnt` is not 0.
4. Unloads, skipping modules that are not loaded: `vca_mgr_extd vca_mgr vca_csm plx87xx
   plx87xx_dma vcablk_bckend vcablkfe vop vca_virtio_net vca_vringh vca_virtio_ring vca_virtio
   vca_csa vca_csa_bus vca_mgr_extd_bus vca_mgr_bus vca_csm_bus vop_bus`. Each `timeout 30 rmmod`,
   polled from the script so a remove stuck in D state cannot hang it; stops at the first failure,
   names the module and prints `dmesg | tail -40`. Never `rmmod -f`.
5. Loads in the order of `debian/vca2-load-modules` with `modprobe` (or `insmod` from `--ko-dir`);
   `NAME=VALUE` arguments go to plx87xx only (e.g. `boot_power_on=0`). Warns on
   `dma hang detected|Probe failed|DMA channels # 0|engine not stopped`.
6. Starts `/usr/sbin/vcactld` detached (`setsid`) and the timer (if it was active or is enabled),
   unless `--no-start`. Prints the node states.

Safe to run twice; a lock directory (`/run/vca-reload.lock`) prevents concurrent runs.
`-n` prints every action without doing it.

## 6. Build results

Command from the task, both kernels, plus `VCA_BUILD_ROLE=node` on 6.12, after every commit:

| Target | Errors | Warnings |
|---|---|---|
| host 6.12.111+deb13-amd64 | 0 | 5, all pre-existing in untouched code (`vca_csm_sysfs.c:174,175`, `vcablk_bcknd_disk.h:41` x2, `vcablk_bcknd_disk.c:707`) |
| host 6.19.14+deb13-amd64 | 0 | same 5 pre-existing |
| node 6.12.111+deb13-amd64 | 0 | 3 pre-existing (`vcablk_bcknd_disk.h:41` x2, `vcablk_bcknd_disk.c:707`) |

No new warnings in touched files. One 6.19 build failed once with an assembler error
`unknown pseudo-op: .ryte` in a compiler temp file (`b`->`r` is a single bit flip) and passed
unchanged on the next run: consistent with the known memory errors on explorare (the build host),
not with the code. The final diff was re-read for corruption.

## 7. Hardware test plan

Before anything: console capture that does not depend on the VCA link (NanoKVM or serial,
`dmesg -w` running), persistent journal on, nodes powered off (`vcactl status` shows
`power_off` for 0/0, 0/1, 0/2) for at least 10 s. Someone able to press the host power button
for the steps marked (H). Grep dmesg after each step for:
`BUG:|Oops|general protection|KASAN|list_del corruption|WARNING: CPU|hung_task|leaked on purpose|timed out|Probe failed|dma hang detected|DMA channels # 0`.

**The first unload runs the OLD, unfixed teardown code of whatever is loaded now.** Get the new
modules in by a route that does not depend on it (step 1).

1. **Install, do not load (no risk).** Build/install the DKMS package from this branch (or build
   in place and use `--ko-dir`). `modinfo -p plx87xx | grep boot_power_on`.
   `tools/vca-reload.sh -n boot_power_on=0` and read the plan it prints.
2. **Get the new modules running (H).** Preferred: put `options plx87xx boot_power_on=0` in
   `/etc/modprobe.d/`, then reboot the host the way that is known to work today, and load with
   `tools/vca-reload.sh --load-only boot_power_on=0` (or the boot-time loader). Alternative
   without a reboot (old code, audit section 1.3 rules): plx87xx loaded > 3 min ago, daemon and
   timer stopped, `sleep 7`, nodes off, then `tools/vca-reload.sh --unload-only` and
   `--load-only boot_power_on=0 --ko-dir <build>`.
   Expect: `boot_power_on=0: node power state left unchanged` per endpoint, no
   `VCA first boot mgr` in `ps -e`, all states still `power_off`, `link_state` down.
   Failure: nodes power on (parameter not applied), `Probe failed`, `DMA channels # 0`.
3. **Client modules alone (low).** `rmmod vca_mgr_extd vca_mgr vca_csm`, then
   `modprobe vca_csm vca_mgr vca_mgr_extd`. Expect clean dmesg, `/dev/vca_mgr0` and `vca0N` back.
   Failure: hang in `vca_mgr_driver_remove` ("waiting for N power/reset thread(s)") or an oops.
4. **EBUSY instead of use-after-free (low).** Start `/usr/sbin/vcactld`;
   `rmmod plx87xx` must fail with "Resource temporarily unavailable"/EBUSY and
   `cat /sys/module/plx87xx/refcnt` be >= 1. Same with only `sleep 300 < /dev/vca_mgr0 &`.
   `tools/vca-reload.sh` must refuse and name the pid. Stop them; refcnt back to 0.
   Failure: rmmod succeeds while the file is open (then expect trouble: reboot).
5. **One endpoint at a time (medium).** Daemon stopped. Find the three NT endpoints under
   `/sys/bus/pci/drivers/plx87xx_vca/`; `echo <cpu2 BDF> > .../unbind`. Expect in order:
   `plx_remove_host entered`, csm/vop teardown (with nodes off: vop "node not responding" lines,
   about 4 s per virtio device if any were added), `plx_lbp_deinit entering`,
   `plx_dp_uninit entered`, no WARN. Then `echo <BDF> > .../bind`: probe as at load, node stays
   off. Repeat for cpu1, then cpu0 last.
   Failure: unbind does not return (note the last line; stack in `/proc/<pid>/stack`),
   `UNEXPECTED RESET SIGNAL`, oops.
6. **Full reload, nodes off (medium, the stage goal).** `tools/vca-reload.sh boot_power_on=0`,
   then run it again. Expect each rmmod to return in a few seconds (vca_csm/plx87xx up to ~4 s per
   virtio device), `all VCA modules unloaded`, load clean, states `power_off` after, vcactld
   running. `dmesg | grep -c "leaked on purpose"` should be 0 (non-zero means the DMA engine did
   not pause: note it, the engine needs a host reboot).
   Failure: "rmmod X timed out", "did not return after 40 s" (stuck remove; H if the console is
   gone), `dma hang detected` after reload.
7. **Power requests with boot_power_on=0 (medium).** `vcactl pwrbtn-short 0 0`: accepted at once
   (no "first time boot manager" message), node goes to `bios_up`/`bios_ready`. Then
   `vcactl pwrbtn-long 0 0` and wait for `power_off`. Repeat `vcactl reset 0 0` with the node in
   BIOS if wanted.
8. **Unload during a button hold (medium).** Node 0 off. `vcactl pwrbtn-long 0 0; rmmod vca_mgr`
   within 1 s: expect it to fail with EBUSY, because the ioctl thread pins vca_mgr until the hold
   ends (F2); no oops. Then `vcactl pwrbtn-long 0 0; rmmod vca_mgr_extd vca_mgr vca_csm plx87xx`
   within 1 s (daemon stopped, no file open): removing plx87xx unregisters vca_mgr's device, whose
   remove completes `cpu_threads_compl` and cuts the hold short; expect rmmod back within a few
   seconds, no oops. A shortened hold may act as a short press and power the node on: reload and
   power it off again afterwards (`vcactl pwrbtn-long 0 0`).
9. **Default parameter, early unload (medium-high).** All nodes off, daemon and timer stopped.
   `tools/vca-reload.sh --no-start boot_power_on=1` (explicit, overriding the modprobe.d option
   from step 2: the first-boot manager runs and starts power-cycling the nodes), then within 10 s, by hand (node states are changing, so the script's
   state check may refuse): `time rmmod vca_mgr_extd vca_mgr vca_csm plx87xx`. Expect
   `plx_first_boot_mgr: stopped by driver removal` for each endpoint and rmmod plx87xx back
   within ~6 s. Then `tools/vca-reload.sh --load-only boot_power_on=0` (it only requires plx87xx
   to be unloaded; modules still loaded are skipped) and power off whichever nodes came up.
   Failure: oops in `plx_card_press_power_button`/`signal_bit`, rmmod hang.
10. **Stretch: nodes idling in BIOS (highest, H).** Power one node on (`vcactl pwrbtn-short 0 0`),
    wait for `bios_ready`, then `tools/vca-reload.sh --allow-bios boot_power_on=0`. Expect the
    same as step 6 and the node to report a BIOS state afterwards; check that the BIOS
    handshake still works after reload (`vcactl status`, then a normal boot command). Unknowns:
    the host leaves `E5_READY` and the node-side A-LUT as they were and clears the device-page
    address. Failure: node stuck in `error`/`resetting`, LBP timeouts in dmesg, node needs
    `pwrbtn-long` + `pwrbtn-short` to recover (acceptable) or the host hangs (H).
    Then all three nodes in BIOS.

## 8. What is most likely to go wrong on hardware

1. **A remove that now waits instead of corrupting memory waits forever.** New unbounded waits on
   local threads: vop worker joins (non-interruptible), vca_mgr thread wait, first-boot manager
   stop. If a vop worker is stuck (e.g. a DMA wait that never returns because the engine hung),
   `rmmod vop`/`vca_csm`/`plx87xx` sits in D state: the script reports it after 40 s, but only a
   reboot clears it.
2. **Node BIOS reaction (stretch goal).** Unload clears the device-page address and frees the
   doorbell IRQ but leaves `E5_READY` and the link-side A-LUT; reload writes `E5_NOT_READY` and
   clears host A-LUT entries (F16). Whether a node idling in BIOS survives that without a power
   cycle is unknown (audit 6.2).
3. **Module references.** vcactld (via `/proc/vca_os_reboot`) and any open `/dev/vca*` now keep
   plx87xx loaded: unload fails with EBUSY unless everything is stopped first (intended). A
   missed `module_put` on some open/release path would make plx87xx unremovable until reboot;
   watch `/sys/module/plx87xx/refcnt` return to 0 in step 4. Also, the first unload after
   installing runs the old code (step 2).

## 9. Review fixes

Branch `review-fixes`, one commit each, build-verified only (host and node, 6.12.111 and
6.19.14; 0 errors, warnings the pre-existing ones of section 6).

* **plx87xx `.shutdown` (host):** no longer the full remove, whose waits (vca_mgr threads, vop
  joins, peer operations) could hang a reboot. It stops the first-boot manager(s) (bounded by a
  hold in progress, about 6 s), withdraws the device-page address (read-back flush), masks the
  doorbells and clears bus master; it frees nothing. Card (node) side unchanged (full remove).
  Shutdown had called the full remove since the original Intel code.
* **plx87xx first-boot manager:** the 500 ms pause between the hold and the short press is
  woken by `kthread_stop()` and followed by a `kthread_should_stop()` check, so a stop there no
  longer presses the button and powers the node on. Comment corrected.
* **plx87xx `plx_stop_first_boot_mgr`:** takes the task with `xchg()`, so concurrent unbinds
  (cpu0 also stops its siblings) cannot stop/put it twice.
* **vca_mgr_extd:** ioctls run under a per-device `ioctrl_mutex` and return `-ENODEV` once
  remove has set `dying` (vca_mgr's pattern); remove waits for an ioctl in progress (EEPROM
  update). vca_csm unchanged: its unlocked `dying` check stays, because holding
  `vca_csm_mutex` across the ioctl would self-deadlock in CSM_START/CSM_STOP and block sysfs
  readers for a whole LBP operation; it needs the deferred rundown (F11).
* **plx87xx_dma `probe_reset`:** default 1 in the host build, 0 in the node build (`HOST` from
  `modules/Kbuild`), settable on both. If the device has a reset method and the reset fails
  (including `-ENOTTY` from `pci_dev_wait()`, which is how "did not come back" is reported),
  probe fails; no reset method: warn and continue as before.
* Test plan step 8 corrected.

## 10. Hardware results (2026-12-08, compono, kernel 6.12.121)

All with no kernel warning, DMAR fault or `dma_hang`:

- full unload + reload, nodes off: pass (many times)
- unbind/rebind of 08:00.0, 05:00.0, 03:00.0 one at a time (daemon stopped): pass
- `vca-reload.sh` started 1 s into `vcactl pwrbtn-long`: waits for vcactl, then reloads: pass
- load with `boot_power_on=1`, unload at once (`--allow-bios --unload-only`): all modules out in 41 s; nodes ended in BIOS, as the review predicted
- reload with node 1 in BIOS (`--allow-bios`), then reset + boot of node 1: pass
- host reboot with the stack loaded (light `.shutdown`): pass, 5 times
- reload with a node OS running: not tried (expected unsafe)

The probe reset wiped the engine's EEPROM tuning (disk read 742 -> 463 MB/s);
`plx_pci.c` now carries those registers across the reset (737 MB/s after).
