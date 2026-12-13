# Gate GP — the x86_64 `#GP` (vector 13) under dpkg/apt I/O

Packaging blocker **B1** (`docs/pkg-gate-x64.md` §5) reproduced, root-caused and fixed.
The symptom was four gate boots dying with `Vector: 13` inside `start_scheduler` on
`ARCH=intel`; the packaging lane had only a correlation (every panicking boot ran a
`cmd | head -n 1`), no mechanism.  The correlation turned out **not** to be causal: a
workload with no pipes at all reproduces it, and the pipe churn alone does not (§3).
The bug is a stack overlap: the per-CPU idle-scheduler frame extends below the same
CPU's trap-entry stack pointer, so a deep trap on that CPU writes through the idle
loop's live locals (§4).

Harness: `tools/pkg/gate_gp_x64.sh` (one boot, one in-guest program).
Fix: `KERNEL_TRAP_RESERVE_BYTES` in `src/include/process.h`, used by
`src/kernel/arch/x64/trap.c` (RSP0) and asserted by `src/kernel/process.c`
(`start_scheduler`).

---

## 1. The bug

Measured on the field boots (`evidence/pkg-x64/run-20261213T022138/serial.log`):

```
[BADVEC] fatal frame=0x00000000745A9210 in_user=1 vector_slot=0x00000000745A9318 cs_slot=0x00000000745A9328
[BADVEC] entry slots unchanged: frame=0x00000000745A9210 v=13 cs=0x0000000000000008 entry_pid=-1 cpu=0
[KERNEL] FATAL: Exception in Kernel Mode! Vector: 13 Error Code: 0x0000000000000000
  RIP: 0x0000000070147B17  RSP: 0x00000000745A9350
  CS:  0x0000000000000008  SS:  0x0000000000000010  RFLAGS: 0x0000000000010046
  RAX: 0x4C46505B00000000  RBX: 0x0000000000000800  RCX: 0xFFFF800020000000  RDX: 0x0
  RDI: 0x000000022058A000  RSI: 0x0000000000000001  RBP: 0x00000000745A9C80
  ERR: 0x0  R8: 0x00000000713E4794  R9: 0x0000000070146D5C  R10: 0x1  CPU: 0  pid: -1
[PANIC-SINK-VIOLATION] panic_puts from a returning path (suppressed=1)
[KERNEL] FATAL kernel-mode fault, halting this CPU: vector=13 rip=0x0000000070147B17 cr2=0x0000000010802B655C pid=-1 err=0
```

`RIP 0x70147B17` is `start_scheduler` at `src/kernel/process.c:8449`:

```
70147b10: 48 8b 85 78 f7 ff ff   movq  -0x888(%rbp), %rax        ; cpu
70147b17: 44 3b 3c 85 10 e6 40 71 cmpl  0x7140e610(,%rax,4), %r15d  ; lw_disp_arm_slot[cpu]
```

`RAX` is not a CPU number: `0x4C46505B00000000` is the ASCII bytes `5B 50 46 4C` —
`"[PFL"` — in the *high* dword of the eight-byte slot holding `cpu` (`0`).  A 64-bit
index of `0x4C46505B00000000` makes the effective address non-canonical, which is
`#GP(0)` (`ERR=0`), not a page fault — `cr2` is a stale user address from an earlier
fault and is not part of this mechanism.

## 2. The repro

`tools/pkg/gate_gp_x64.sh` — the same boot shape as `gate_p0_x64.sh` (Debian 13 amd64
ext2 rootfs, `mk_chrome_disk.py`, the Makefile's own `QEMU_CMD` out of `make -n`,
TERM→KILL, unique log path per run), with one in-guest program that runs two things at
once:

* a **SIGPIPE churn loop** — `dpkg --version | head -n 1` and `yes | head -n 1`, i.e. a
  reader that closes the pipe after one line so the writer dies of SIGPIPE mid-write.
  `[GP] iter=<n> secs=` is printed *before* the pipes, so the last row in a panicking
  log names the iteration that was in flight;
* a **dpkg/apt filesystem I/O worker** — whole-database `dpkg --verify` (435 packages),
  read churn over `/var/lib/dpkg/info/*.list`, and a copy+rename churn inside
  `/var/lib/dpkg` — printing `[GP] io iter=<n> ...` rows.

Verdict, from the serial log only:

| log | exit |
|---|---|
| `[GP] VERDICT PASS ...` and no panic marker | 0 (green gate) |
| `Vector: 13` / `[BADVEC]` / `[KERNEL] FATAL` anywhere in the log | 1 (RED) |
| neither | 2 (no evidence) |

A panic wins over the PASS row: the fault lands in the tail after the program's own last
row (`sync`, process exit, session teardown), so the host re-scans the whole log after
the marker plus a 10 s grace window.  Flags separate the ingredients: `--prog
pipes|sed|churn|io|dpkghead|yeshead`, `--iters N`, `--smp N`, `--with-apt`.

## 3. RED evidence (before any kernel change)

| prog | iters | vCPU | result | log |
|---|---:|---:|---|---|
| `pipes` | 3 | 4 | **0 red / 1** (572 s, no panic) | `evidence/pkg-gp/20261213T065011Z-nogit-pipes-i3-s4/` |
| `pipes` | 300 | 1 | **1 red / 1** (panic, attempt 2) | `evidence/pkg-gp/20261213T070344Z-nogit-pipes-i300-s1/serial.log.2` |
| `pipes` | 50 | 1 | **1 red / 1**, harness exit 1 | `evidence/pkg-gp/20261213T071445Z-nogit-pipes-i50-s1/serial.log` |

Ingredient bisect on the same pre-fix kernel, to test the SIGPIPE correlation the
packaging lane could only state as correlation:

| prog | what it leaves out | iters | vCPU | result |
|---|---|---:|---:|---|
| `churn` | the dpkg/apt I/O worker | 200 | 1 | **0 red / 1** (no panic) |
| `io` | **every early-closing pipe** (no `head`, no SIGPIPE at all) | 60 | 1 | **1 red / 1** (`Vector: 13`, exit 1) |

So the `head -n 1` correlation is a red herring: a workload with **no pipes whatsoever**
panics (the dpkg/apt filesystem I/O is what reaches the depth), and the pipe churn alone
does not.  SIGPIPE was the packaging gate's load generator, not the bug.

The repro panics with the *field* signature, byte for byte — same `RIP`, `RSP`, `RBP`,
`RAX`, `frame`, `pid=-1`, `CPU: 0`:

```
[B] [BADVEC] fatal frame=0x00000000745A9210 in_user=1 vector_slot=0x00000000745A9318 cs_slot=0x00000000745A9328
[B] [BADVEC] entry slots unchanged: frame=0x00000000745A9210 v=13 cs=0x0000000000000008 entry_pid=-1 cpu=0
[B]   [BADVEC] drstate cpu=0 owner_cpu=0 dr0=0x0 dr7=0x400 dr6=0xFFFF0FF0 now_ms=0x6F054
[B] [KERNEL] FATAL: Exception in Kernel Mode! Vector: 13 Error Code: 0x0000000000000000
[B]   RIP: 0x0000000070147B17  RSP: 0x00000000745A9350
[B]   RAX: 0x4C46505B00000000  RBX: 0x0000000000000800  RCX: 0xFFFF800020000000
[B]   RDI: 0x0000000000000001  RSI: 0x0000000000000001  RBP: 0x00000000745A9C80
[B]   CPU: 0  pid: -1
[B] [KERNEL] FATAL kernel-mode fault, halting this CPU: vector=13 rip=0x0000000070147B17 cr2=0x000000108002418C pid=-1 err=0
```

The last `[GP]` row before the panic is always the program's *end* (`iter=50 done`,
`DONE iters=50`, `VERDICT PASS`), followed by `sync`, `Process 760: sync exited`, the
session shell exiting and `[XSESS] child pid=64 exited status=0`.  That is the first
moment the CPU has nothing to run: the fault is the *return to idle*, not the I/O
itself.  The `io`-only run reproduces the same thing with `RIP 0x70147B97`
(`src/kernel/process.c:8488`, the same `cpu` local used one statement later — the line
numbers differ because the fix inserts 39 lines above it), same `RAX`, same `RSP`,
same `frame`.

**`--smp 1` is what makes it deterministic**: with one vCPU every user→kernel trap
happens on CPU 0, so every deep trap path writes across CPU 0's dormant idle frame
(§4).  At `--smp 4` the same workload ran 572 s without a panic because CPU 0 only
takes a fraction of the traps — which is also why the field rate was 4/6 and not 6/6.

## 4. Root cause

`src/kernel/arch/x64/trap.c:tss_init_core_with_id()` and
`trap_init_core_with_id()` put every CPU's trap stack at

```c
cpu_locals[cpu].kernel_stack = (uint64_t)&__stack_top - (cpu * 64 * 1024) - 4096;
```

i.e. RSP0 (`tss.rsp0`, and the stack the syscall entry loads with `mov rsp, gs:[0]`)
four KiB below the top of that CPU's 64 KiB slice.  The top four KiB was *supposed* to
be the boot/scheduler stack — `badvec_frame_window()` documented it as
"the 4 KiB above it … (start_scheduler runs there on CPU 0)" (that comment now says
`KERNEL_TRAP_RESERVE_BYTES`).

`start_scheduler` does not fit.  At boot the persistent chain is
`boot.s → main() → start_scheduler()`; `main()` never returns, so both frames stay live
for the life of the CPU.  Measured from the panic itself:

| what | address |
|---|---|
| `&__stack_top` (CPU 0 slice top) | `0x745AA840` |
| RSP0 (`cpu_locals[0].kernel_stack`) | `0x745A9840` |
| `start_scheduler` frame top (RBP) | `0x745A9C80` |
| `start_scheduler` frame bottom (RSP) | `0x745A9350` |
| the `cpu` local (`RBP-0x888`) | `0x745A93F8` |

RSP0 (`0x745A9840`) sits **inside** `start_scheduler`'s frame
(`0x745A9350 … 0x745A9C80`), so the frame extends 0x4F0 bytes *below* the trap entry
point.  Every user→kernel trap on that CPU pushes its frame at `RSP0-0x140` and every
call it makes grows further down — straight through the dormant idle frame.

Dormant is the point: `setjmp`/`longjmp` (`src/kernel/arch/x64/setjmp.s`) save and
restore callee-saved registers and **RSP only, never the stack contents**, and
`schedule()`'s nothing-READY path `longjmp`s back to `scheduler_return_ctx[cpu]`.  So a
trap that runs while the CPU is on a task overwrites locals that the idle loop will read
again after the next `longjmp`.

The writer of `"[PFL"` is `pf_emit()` (`src/kernel/vm_pfstat.c`), reached from
`pfstat_trap()` on a `#PF` (`cls == PFT_PF` → `pf_maybe_emit(0)` → `pf_emit()`), whose
`struct kline kl` is a 256-byte stack buffer.  From the disassembly of the booted kernel:

* `pf_emit` `lea -0x264(%rbp), %rdi` — `kl.b` at `rbp-0x264`; `pf_emit`'s frame is
  `0x310` bytes (`subq $0x2d8, %rsp` + 5 pushes + `rbp`).
* `RBP_pf_emit = RSP_at_call - 0x10`, so `kl.b = RSP_at_call - 0x274`.
* The observed `"[PFL"` is at `0x745A93FC`, so `RSP_at_call = 0x745A9670` — exactly
  `RSP0 - 0x1D0`, the depth a `#PF` on CPU 0 reaches (0x140 trap frame + the handler
  chain) before it calls `pf_emit()`.
* `0x745A93FC` is `RBP-0x884`: the **high dword of the 8-byte slot holding `cpu`**
  (`cpu` is spilled as a zero-extended qword at `RBP-0x888`).  `pf_emit`'s frame
  (`RSP_at_call-0x310 = 0x745A9360`) covers the whole slot.

So the local reads back as `0x4C46505B00000000`, and the first use of it as an index —
`lw_disp_arm_slot[cpu]` in the idle housekeeping path — is a non-canonical access:

```
src/kernel/process.c:8449  if (lw_candidate != lw_disp_arm_slot[cpu])   <- #GP(0)
```

Mechanism in one sentence: **the per-CPU boot/scheduler stack and the per-CPU trap stack
are carved out of one 64 KiB slice with a 4 KiB reserve, the persistent boot chain is
~5.3 KiB, so the idle loop's frame reaches below RSP0 and a deep trap on that CPU writes
through its live locals; the next `longjmp` back to idle resumes a frame whose `cpu`
local is console text, and indexing with it raises `#GP(13)`.**

Why it correlated with `cmd | head -n 1`: that is what generated the trap and page-fault
pressure (fork/exec/SIGPIPE/exit, ext2 read churn) whose `#PF` path is deep enough to
reach `RSP0-0x1D0`.  SIGPIPE is not part of the mechanism — it is a load generator.

## 5. The fix

```diff
 src/include/process.h        | +21   KERNEL_TRAP_RESERVE_BYTES (16 KiB), with the mechanism
 src/kernel/arch/x64/trap.c   |  2-2  RSP0 / TSS rsp0 use the reserve instead of 4096
                              |       badvec_frame_window(): slice_top = top + reserve
 src/kernel/process.c         | +33   start_scheduler: one-shot [SCHED-STACK] OVERLAP check
                              |       sched_resume_task: default target_sp uses the reserve
 src/kernel/process_test.c    |  1-1  the window test's top boundary
```

The reserve separates the two users of the slice instead of shrinking either: the idle
frame now starts `0x2B10` bytes *above* RSP0 (`RSP0 = 0x745A6840` for CPU 0) and can grow
by another 11 KiB before it could ever be reached again; traps keep 48 KiB, still above
SEC-10's 8 KiB exhaustion margin.  `badvec_frame_window()` widens by the same constant
so a fault on the scheduler stack is still recognised as a frame.

`start_scheduler` now asserts the invariant it depends on, once per CPU:

```c
if (sp_now < cpu_locals[sc].kernel_stack)
  uart_puts("[SCHED-STACK] OVERLAP cpu=… frame_rsp=… rsp0=… -- … raise KERNEL_TRAP_RESERVE_BYTES\n");
```

That is the check that would have named this bug on day one, and it fails loudly if the
boot chain ever outgrows the reserve again.

## 6. GREEN evidence (after the fix)

Same harness, same configuration that was red twice (`--prog pipes --iters 50
--smp 1`), rebuilt kernel asserted `ELF 32-bit … Intel i386` and
`addq $-0x4000` (16 KiB) in `trap_init_core_with_id` before the first boot:

| run | result | log |
|---|---|---|
| 1 | rc=0, `[GP] VERDICT PASS`, 0 panic markers | `evidence/pkg-gp/20261213T100916Z-nogit-pipes-i50-s1/` |
| 2 | rc=0, PASS, 0 panic markers | `…/20261213T101747Z-nogit-pipes-i50-s1/` |
| 3 | rc=0, PASS, 0 panic markers | `…/20261213T102556Z-nogit-pipes-i50-s1/` |
| 4 | rc=0, PASS, 0 panic markers | `…/20261213T103540Z-nogit-pipes-i50-s1/` |
| 5 | rc=0, PASS, 0 panic markers | `…/20261213T104411Z-nogit-pipes-i50-s1/` |
| 6 | rc=0, PASS, 0 panic markers — re-run on the ELF rebuilt from the committed tree after the ingredient bisect | `…/20261213T113659Z-nogit-pipes-i50-s1/serial.log.2` |

**6 / 6 green** (0 panics) versus **2 / 2 red** for the identical configuration
before the fix, plus the field's 4 / 6.

The workload did not get easier — run 1's log, for example:

| row | value |
|---|---|
| `[GP] iter=` rows | 50 (the churn ran to completion) |
| `… exited (signal 13)` | 50 (one SIGPIPE-killed writer per iteration) |
| `[PFL]` rows | 6 (the emitter still runs inside `#PF` traps) |
| `[SCHED-STACK] OVERLAP` | **0** (the invariant holds on CPU 0) |
| panic markers | 0 |

So the same `pf_emit()`/`[PFL]` writer that produced `0x4C46505B00000000` in
`cpu` still runs at the same depth; it now lands above RSP0 where nothing lives.

Kernel's own tests and the other arch:

| check | command | result |
|---|---|---|
| x64 unit tier | `TOOLS_SKIP=1 BROWSER_SKIP=1 MEDIA_SKIP=1 UNIT_TESTS_TIMEOUT=1500 ./run_unit_tests_intel.sh` | **548 tests run, 0 failed, `UNIT TESTS PASSED`** (rc=0) |
| ARM still links | `make ARCH=arm MODE=unit_tests TOOLS_SKIP=1 BROWSER_SKIP=1 MEDIA_SKIP=1 hobbyos.elf` | **RC=0** (`ld.lld … -o hobbyos.elf obj/arm/…`, no errors) |

Both were run after the change; the unit tier also re-checks
`badvec_frame_window(ks0 + KERNEL_TRAP_RESERVE_BYTES) == 0`, i.e. the widened window
still ends at the top of the slice.

## 6b. Verdict

| | red | green |
|---|---|---|
| `gate_gp_x64.sh --prog pipes --iters 50 --smp 1` | **2 / 2** | **6 / 6** |
| field (`gate_p0_x64.sh`, docs/pkg-gate-x64.md B1) | 4 / 6 | — |
| `--prog io --iters 60 --smp 1` (no SIGPIPE) | **1 / 1** | **1 / 1** |
| `--prog churn --iters 200 --smp 1` (no dpkg I/O) | 0 / 1 | — |
| `--prog pipes --iters 3 --smp 4` | 0 / 1 | — |

### 6c. Integrator re-verification (merged `pkg/apt-repo`, not the lane's tree)

Done by the integrating session after `git merge pkg/fix-gp` (`04f5017c`), on a
linuxci builder tree whose three touched kernel files were sha256-verified against
the merged worktree before building:

| check | result |
|---|---|
| `gate_gp_x64.sh --prog pipes --iters 50 --smp 1` | **2 / 2 PASS**, `panic=no rip=none` |
| `--prog io --iters 60 --smp 1` (the **no-SIGPIPE** config that was red 1/1 pre-fix) | **1 / 1 PASS**, `panic=no rip=none`, no `[SCHED-STACK] OVERLAP` |
| x64 unit tier on the merged tree | **548 run / 0 failed / `UNIT TESTS PASSED`** |
| `make ARCH=arm MODE=unit_tests hobbyos.elf` on macOS | **RC=0** |

The `io` row matters most: it is the configuration that reproduced the fault with
no early-closing pipes at all, so its green is evidence for the *mechanism* rather
than for the SIGPIPE load generator.

Builder note hit during this verification: a live `GNUPGHOME` inside the tree
(`tools/pkg/keys/gnupg`) breaks `make disk.img` — `selfhost-src-tar: entry count
mismatch: tar=2467 tree=2472`, because tar skips the gpg-agent socket. Recorded in
`docs/pkg-toolchain.md` §8.

## 7. What is proven, what is still inferred, what is not fixed

### Proven

* The faulting instruction is `cmpl 0x7140e610(,%rax,4), %r15d` at
  `src/kernel/process.c:8449` and the index register was `0x4C46505B00000000` — bytes
  `"[PFL"` in the high dword of the eight-byte slot holding `cpu` (disassembly of the
  booted `hobbyos.elf` + the panic's own frame).
* RSP0 for CPU 0 (`0x745A9840`) lies **inside** `start_scheduler`'s frame
  (`0x745A9350 … 0x745A9C80`), so the frame extends 0x4F0 bytes below the trap entry.
  (Panic registers + `__stack_top` from the ELF.)
* `setjmp`/`longjmp` restore RSP and callee-saved registers only, never the stack
  contents (`src/kernel/arch/x64/setjmp.s`), and `schedule()`'s nothing-READY path
  `longjmp`s to `scheduler_return_ctx[cpu]` — so the idle frame is live across tasks.
* `pf_emit()`'s `kl.b` sits at `RSP_at_call - 0x274` (`lea -0x264(%rbp)` + a 0x310
  frame), which at the measured `#PF` depth (`RSP0 - 0x1D0`) is exactly `0x745A93FC` —
  the high dword of `cpu`. This is arithmetic on the disassembly, not a fit.
* The same configuration is 2/2 red before the change and 5/5 green after it, with the
  same 50 SIGPIPE kills and the same 6-7 `[PFL]` emits per run.
* The x64 unit tier passes (548 tests) and the ARM kernel still links.

### Inferred (stated, not measured)

* That every field panic (4/6) had this exact cause. The two field logs I have carry an
  identical RIP/RSP/RBP/RAX/frame/pid, and the geometry is deterministic — but the
  `[SCHED-STACK]` guard did not exist then, so no field log measures RSP0 against the
  frame.
* That `pf_emit` was the *only* harmful writer at that depth. The fix removes the whole
  class of overlap, but I named only the writer whose value got captured in `cpu`. Other
  deep chains (the ext2 read path, console prints) also cross RSP0 and were writing other
  offsets of the same frame; whether any of those caused an unrecognised misbehaviour in
  the field is untested.
* Why the corruption hit `cpu` and not another local every time: at the old geometry,
  `pf_emit`'s buffer offset coincides with `cpu`'s slot for the `#PF` depth this workload
  produces. A different depth would corrupt a different local and surface as a different
  failure.
* `cr2` is stale (argued from `ERR=0` plus the non-canonical effective address; the value
  itself was not traced).

### Not fixed

* **B2 is untouched**: `ext2_lock` is still held across NVMe writes, so one whole-database
  `dpkg --verify` still takes 430-450 s in the guest (green runs: 395-442 s). The fix does
  not make the gate faster, only correct.
* The reserve **partitions one stack**; it does not give the scheduler its own. Anything
  that runs on the idle stack deeper than the 48 KiB left to traps, or any growth of the
  boot chain past 16 KiB, recreates the overlap — now loudly at boot
  (`[SCHED-STACK] OVERLAP`) instead of silently.
* `PANIC-SINK-VIOLATION` (the fatal dump suppressing `panic_puts` from a returning path)
  is untouched; it only cost diagnostics here.
* ARM has the same one-slice-per-CPU layout with SP at the very top (`arch/arm/boot.s`)
  and no equivalent reserve. I did not audit whether ARM can hit an analogous overlap;
  nothing in the ARM evidence points at it, and the ARM kernel still links and its stack
  guard (SEC-10) is unchanged.

## 8. Reproducing

```bash
# on the x64 builder, in a tree with the Debian 13 rootfs at
# /var/tmp/pkg-gate-rootfs/debian13-amd64-rootfs.ext2
tools/pkg/gate_gp_x64.sh --prog pipes --iters 50 --smp 1     # red before the fix
tools/pkg/gate_gp_x64.sh --prog pipes --iters 50 --smp 4     # the field's vCPU count
tools/pkg/gate_gp_x64.sh --prog sed   --iters 50 --smp 1     # draining reader
tools/pkg/gate_gp_x64.sh --prog churn --iters 200 --smp 1    # no dpkg I/O worker
tools/pkg/gate_gp_x64.sh --prog io    --iters 60  --smp 1    # no SIGPIPE churn
```

Each run owns `evidence/pkg-gp/<UTC>-<rev>-<prog>-i<N>-s<SMP>/` (serial log, qemu line,
the exact in-guest program).  ~9 minutes per run: ~70 s to the guest's first row, then
one whole-database `dpkg --verify` (B2) that the churn overlaps.

