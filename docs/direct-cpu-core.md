# The Direct x86 CPU core

Core Options > System > CPU Core (Restart) > Direct x86 (Experimental), on
x86-64 Linux and Windows, where it is the default. The recompiler (TCG), the
only core on other hosts, runs exactly as before when it is selected: the direct core's hooks are behind
one flag that is then never set, and the machine's RAM is allocated as it
always was.

## What it is

The guest is x86-32 and so is the host. A block the direct core takes is
the guest's own instructions, re-encoded for 64-bit mode
(`target/i386/direct/xd-translate.c`):

- the guest's registers are the host's (ESP in R12), its flags the host's
  flags, for as long as direct blocks run one after the other; its x87
  stack, MMX and XMM registers and their control and status words the
  host's too, from the first block with such an instruction on (below);
- a memory operand is the host address of the guest's. Guest memory is
  mapped a second time, by the host's MMU, in 4 GiB of address space of its
  own (the mirror, `target/i386/direct/xd-host.c`): no soft TLB lookup;
- a direct block is a TranslationBlock like TCG's (`accel/tcg/xd-glue.c`):
  found, chained, invalidated and counted off the instruction budget the
  same way, so the Xbox's time and everything timed by it are the same
  under both cores.

A supported first instruction may straddle two executable RAM pages. This
case translates exactly one instruction: the decoder asks for more bytes only
when its first-page span is incomplete, and borrows at most 15 bytes in a
translation-local buffer. The second page must pass a nonfaulting RAM probe
and the ordinary executable-page admission. Unknown, device and unsupported
mappings keep the original TCG path. Two virtual pages aliasing the same
physical page also keep TCG: the existing precise SMC slot-zero extent does
not cover their wrapped second-page prefix. Both distinct physical code pages
use the normal
TB locks, remap checks and self-modifying-code invalidation, including the
standard restart when their lock order changes. The buffer is consumed before
translation returns; generated code retains no pointer to it. A fixed target
uses the existing computed-jump cache only when its complete first-page suffix
is already in the current block's byte loan and the decoder proves that prefix
needs more bytes. This inspection is limited to the last 14 bytes of the same
page, at or after the block entry. It does not look backwards or fetch another
page. Legal one-page instructions, known unsupported instructions and targets
outside the loan retain the original fixed-exit policy. This avoids an
unpatchable static exit that would spill
before every two-page target. Cache misses keep the existing spill/lookup;
second-page INVLPG clears the preceding page's cache generation, and physical
code invalidation removes its entry. Other fixed exits retain their original
policy, and ordinary one-page blocks keep their existing translation bounds. No speedup is implied
by admitting this additional instruction case.

The soft TLB stays the authority on guest memory. A page of the mirror is
mapped when an access faults on it and the soft TLB says the page is plain
RAM for that access, right now (a store to a clean page of data makes it
dirty there and then, as the soft TLB's slow path does). It is made
read-only when the soft TLB traps writes again (a device took the dirty
bits, code was translated from the page) and unmapped when the page is
watched (a renderer's surface, the audio processor's RAM) or flushed
(INVLPG). Every other access - a device register, a watched page, a page
with translated code, a page fault of the guest's - leaves the block at
that instruction, which a one-instruction TCG block runs. An instruction
that does this three times (a device access: once) has its block left to
TCG from then on.

A fault costs microseconds where the soft TLB's refill costs a fraction
of one, so the mirror's pages are not dropped when the soft TLB's entries
are, unless they have to be:

- a flush the guest asks for (it writes CR0, CR3 or CR4; or the soft
  TLB's large-page rule turns an INVLPG into one) keeps every page whose
  page-table entries are what they were when it was mapped. The glue
  keeps a copy of the page directory and of each page table a mapped
  page went through, compares them, and unmaps the pages whose entries
  changed (32-bit paging without PAE; anything else drops every page);
- when the pages a device watches change, only those pages are unmapped;
- a change of the memory map, a reset or a loaded state drops every
  page, as before.

The computed cache can also borrow a TCG block's code. Invalidating such a
block retires the cache generation: a PC-relative block can have more than one
virtual alias, and a raw cached target cannot check its invalid flag. Direct
blocks still retire only their exact owned entry. This preserves stale-code
refusal with CPU Boost's ordinary jump-cache retention. It conservatively
updates all 64 generation words only for TCG owners that have ever published
a computed target. A sticky atomic byte in the existing TB metadata records
publication and survives retained-TB recycling; unpublished owners do not
cool the cache. Publication rechecks the invalid flag after a fence paired
with retirement, closing concurrent publication/invalidation. No field or
cache capacity grows, and no speedup is claimed. The asset-free
`test-xd-tcg-cache-invalidation.py` checks this ownership path and its negative
controls; `test-direct-crosspage-rom.py` prepares an eleven-case full-machine
ROM, including a write through a second-page physical alias. Running that ROM
requires an explicit graphics-context lease, even though its assertions are CPU
checks. These correctness tests do not establish a performance improvement.

A return, a jump or call to another page and any other computed jump
looks its target up in a table of the direct blocks entered that way
(65,536 entries, keyed by the address and by the form of the CPU state's
flags the block was made for - the processor mode, the FPU's
lazy-switching bits and precision) and jumps to its code; failing that,
once the registers are stored, in a second table of the recompiler's
blocks entered from direct ones; failing that it asks the recompiler's
lookup, which fills them in. A block's place in the table is told from
all of its address (functions are aligned and a game's sections far
apart: by the low bits alone they kept taking each other's place), and
the table lasts: an invalidated block takes its own entry with it, and a
page the guest flushes from its TLB takes the table only when a block of
it is at an address in that page. (Every invalidation and every INVLPG
used to forget the whole table - 88 times a frame in a fight of Dead or
Alive 3, each followed by a few hundred returns that had to ask the
lookup.)

TCG also runs what the translator does not take: anything privileged,
far control transfers, 16-bit addressing, the instructions a Pentium III
does not have, a few of floating point's (below), the string
instructions that compare under REP, and code outside 32-bit flat ring 0
protected mode. A block is direct from its first instruction to its jump
or not at all: one that stopped at such an instruction would hand the
guest's registers over to TCG and take them back every time it ran. For
the same reason a direct block that keeps leaving for a TCG block (64
times within 128,000 guest instructions) is given to TCG as well, and so
on backwards, until the code that runs together is of one kind. Not so
for floating-point code, which TCG runs many times slower than the host
does: a block that has three x87, MMX or SSE instructions before one the
translator does not take ends before that instruction, and a block with
floating-point instructions is never given to TCG for leaving. An integer
block observed leaving with live floating-point context remembers that
affinity for its translated lifetime. Later integer-only visits do not
promote it merely for handoffs; fault and I/O learning remain independent.
The PC-level learner also remembers why it promoted a site. A later computed
lookup or fixed-exit callback with freshly spilled floating-point state can
revoke a handoff-only promotion. It retires the selected TCG target before
retrying translation. The fixed callback identifies its actual linked exit;
normal invalidation resets that stub's following jump to the CPU exit before
the callback returns. It does not replay the source block. Pending forced
execution, debugging, fault and I/O policies are preserved. Older retained
TCG code is regenerated in eligible contexts; other already-live variants
may still run until normally retired. Cached computed hits retain their
existing path and key format. Recovery uses the existing cold callbacks,
not an additional call on every native handoff.

## Floating point, MMX and SSE

The guest is a Pentium III and so, in what matters here, is the host: an
x87, MMX or SSE instruction is the same instruction, with its memory
operand re-encoded as any other. What had to be made is where its state
is.

- **The state is the host's while direct blocks run.** The guest's x87
  stack, top, tags, control and status words are the host's x87's, its
  XMM0-XMM7 the host's, its MXCSR the host's. A byte beside the CPU state
  says so (`xd_fp_live`).
- **It moves when it has to.** A block with such an instruction tests the
  byte where it tests the budget, and when the state is still the CPU
  state's, the glue makes an FXSAVE image of it (`xd_fp_fill`) and a
  thunk loads it with FXRSTOR. Whatever leaves direct code for anything
  else - a TCG block, the lookup, a fault TCG is to run - goes through
  the thunk that stores the registers, which stores the image with FXSAVE,
  gives the host its own control words back (FNINIT, the control word and
  MXCSR C code and TCG's blocks ran with) and has the glue turn the image
  into the CPU state (`xd_fp_spill`). Blocks of integer instructions do
  neither. In the image the registers are by their place on the stack and
  have a tag bit each; the CPU state has them by number with a tag byte
  each; MMX registers are the x87 registers' low 64 bits in both.
- **A fault** on the mirror finds the fault stub, which stores the image
  before it calls C and loads it when the access is to be run again. A
  page fault on a floating-point operand has changed nothing of the
  state, so "nothing changed for the faulting instruction" holds for
  these too. A fault that is not the mirror's - a divide error, MOVAPS of
  an address off its 16-byte boundary - is taken by the same handlers
  when it comes from a block's code (R13 is the mirror's base there and
  in no other code) and the instruction is run by TCG, which gives the
  guest its #DE or #GP.
- **When it may not be the host's.** No block gets floating-point
  instructions when TCG would raise an exception for them from the
  block's own flags (CR0.EM or CR0.TS: #NM; SSE without CR4.OSFXSR: #UD),
  or while the guest has an x87 or SSE exception unmasked or pending: the
  host would raise it on this process. A block made before that leaves
  before its first instruction, for TCG to run (`xd_bail`).
- **FLDCW** is loaded by the block when it changes the rounding mode and
  nothing else (MSVC's float-to-integer conversion: twice a conversion).
  One that changes the precision or an exception's mask is TCG's: its
  blocks are made for one precision.
- **The last instruction's address** (FIP, FCS) and its operand's (FDP,
  FDS) are not the host's to give: a block stores the guest's into the
  CPU state for the last of its instructions that sets each, as TCG's
  blocks do at their end with CPU Boost. Only a fault in the middle of a
  block sees an older one.
- **The transcendental instructions** (F2XM1, FYL2X, FPTAN, FPATAN,
  FYL2XP1, FSINCOS, FSIN, FCOS) give what TCG gives for them: a
  processor's results are its own and differ between makes. The block
  calls TCG's helper on the CPU state's x87 half, with the image stored
  and loaded around it, and stays a block. (A fight of Dead or Alive 3
  runs 3,500 of them a frame.)
- **Left to TCG**: FNINIT, FLDENV and FNSTENV, FNSAVE and FRSTOR, FXSAVE
  and FXRSTOR, LDMXCSR, FBLD and FBSTP, FXTRACT, FNOP; RSQRTPS, RSQRTSS,
  RCPPS and RCPSS (approximations, each make's own); MASKMOVQ; every
  instruction a Pentium III does not have (TCG raises #UD). (EMMS is
  the host's: the recompiler's now sets the top of the x87 stack to zero
  as a processor does.)
- **Windows**: XMM6-XMM15 are the caller's to keep there. XMM6 and XMM7
  are stored beside the image when the state is loaded and put back when
  it is stored; XMM8-XMM15, which no block touches, go through the image
  (FXRSTOR loads all sixteen).
- **AVX hosts**: VZEROUPPER before the image is loaded, so the guest's
  SSE instructions do not run against upper halves C code left dirty.

A round trip of the state costs a few hundred cycles, so what made code
leave had to go too:

- **REP MOVS and REP STOS** are the host's own, on host addresses. TCG
  counts an iteration as an instruction and may leave between two: a
  block runs as many iterations as the budget still pays for, and leaves
  with RF set, as TCG leaves between iterations, when some are left. A
  count going backwards (DF) is TCG's. MOVS, STOS, LODS, CMPS and SCAS
  without REP are loads, stores and compares.
- **DIV and IDIV** are the host's; a divide error is the fault above.
- the table of computed jumps, as above.

Flags an instruction leaves undefined (OF after a shift by more than one,
or everything after DIV, for example) are the host processor's in a
direct block and QEMU's in a TCG block.

## What is checked, and what is not

- `libretro/tests/test-xd-translate.py`: about 4,100 instruction sequences
  (190,000 runs), each run from the same registers, flags and memory by
  the processor itself (in 32-bit compatibility mode) and as the block
  made of it; registers, flags, the next address and all of memory must
  match, also when the block is asked to leave before it starts. For the
  1,450 sequences with x87, MMX or SSE instructions (56,000 runs) both
  start from the same FXSAVE image - any stack depth and top, tags,
  NaNs, denormals, infinities, encodings no number has, 24, 53 and 64
  bits of precision, the four rounding modes, flush-to-zero and
  denormals-are-zeros - and the images they end with must match too
  (but for the last instruction's address, which a block keeps
  elsewhere), every form the translator takes among them, MMX after x87
  and SSE beside both. The string instructions run forwards and
  backwards and over each other; DIV and IDIV where they do not fault.
  Then what no processor run can show: the floating-point state is not
  loaded for a block without such instructions and is the host's no
  longer when the block has left; the host's own control words are back;
  a block refused the state, or come to an FLDCW of another precision,
  leaves with nothing done; FIP and FDP; the registers and flags around
  a called helper; REP MOVSD cut by the budget; a fault's registers
  inside REP MOVS. x86-64 Linux.
- `libretro/tests/test-xd-host.py`: the mirror, and its protection by
  another thread while the CPU thread maps (also under ThreadSanitizer).
- `libretro/tests/run.sh`: `rom/direct-core.asm` (aliases, remapping, TLB
  flushes, page faults and the flags they are taken with, rewritten code,
  wrapping addresses, with paging on), `rom/direct-fp.asm` (x87 through
  loops and calls, FLDCW, the compare-and-jump forms, SSE and MMX; #PF on
  an x87 operand with values on the stack, REP MOVSD into a page that is
  not present, #DE, #GP from MOVAPS, #NM, an exception unmasked, the
  transcendental instructions, FNSTENV, a device register read between
  x87 instructions) and the CPU test ROMs, each under both cores with CPU
  Boost on and off: the same RAM and sound, and blocks did run directly.
  A guest that reloads CR3 2,000 times has its pages mapped once (the
  first version of this core mapped them 2,000 times, a fault each).

### The two cores' floating point

The direct core's floating point is the processor's. The recompiler's is
that only with the Hard FPU option off; with it on (the default) it
computes the x87 in doubles and keeps the stack in each block's own
temporaries. `run.sh` therefore compares the ROMs with floating point
under both cores with Hard FPU off as well - the same RAM and sound in
every one - and with the default has one exception, written out there:

- `rom/direct-fp.asm`: the recompiler with Hard FPU on fails case 6 (FLD,
  then FADD of a page that is not present: after the page fault the sum
  is the operand alone, 40490fdb for 40690fdb). The values of the x87
  registers a block has changed are in the block's temporaries, and are
  the old ones in the CPU state whenever the block is left in the
  middle: a page fault of any instruction of it, FP or not, and the
  first access to a device at a place in the code (the block is made
  again to end there). The second of these reaches the direct core with
  Hard FPU on too, through the blocks it leaves to the recompiler. The
  ROM is compared with Hard FPU off; under the direct core with Hard FPU
  on it has to give the same bytes as with it off; and the recompiler
  with Hard FPU on is held to failing at case 6 alone, so that a fix or
  a new difference shows. The fix (the block's registers kept where a
  restore finds them) is to come; flushing before each memory access
  costs the hard FPU half its speed.

Two differences found with these ROMs were the recompiler's, with Hard
FPU on or off, and are gone: FCMOV moved an 80-bit register as a double
under Hard FPU (`rom/fcmov-80.asm` now passes with it on); and a register
written as an MMX register kept its old exponent field where a processor
sets it to all ones, and EMMS left the top of the stack where it was
where a processor makes it zero (`rom/mmx-tags.asm` now asserts what a
processor does - measured on the host, as the SDM's table has it - and
is compared to the byte of RAM again).

Known and not compared: the recompiler's Hard FPU does not set the
inexact flag (case 13's FNSTENV image would differ in it once case 6
passes), and CVTPI2PS with a memory source enters MMX mode under both
cores where a processor leaves the x87 state alone.

Not the processor's in a direct block, by choice: the transcendental
instructions (the recompiler's helpers), and whatever TCG runs because a
block was not taken.

`libretro/tests/test-xd-host-win.c` is the mirror's test on Windows:
pages shown to read and then to write, protected and written again, the
page between two mapped pages, unmapping and flushing, with no mapping
refused and no other page lost. `run.sh` builds and runs it wherever it
tests the DLL (natively, and under Wine in CI).

Dead or Alive 3 has been run on Linux from power-on to its menus (4,500
frames with scripted input, OpenGL on a software rasteriser) and through
2,200 frames of a fight from a saved state, whose last frame was looked
at. The Windows core (placeholders, a vectored exception handler, the
Windows calling convention in the thunks) has been cross-built and run
under Wine 9 with `rom/direct-fp.asm` and eleven of the other ROMs: the
same RAM and sound as the recompiler with Hard FPU off, as on Linux, with
floating-point blocks, helper calls, the #DEs and the #GP taken through
the exception handler. Wine refuses most of the mirror's mappings (it
has no placeholders for single pages), so most memory operands were
TCG's there; nobody has run it on Windows itself. The renderer's use of
guest RAM as a Vulkan buffer has not been run with the RAM this core
allocates (shared memory instead of anonymous memory).

## Speed

Dead or Alive 3, 2,200 frames of a fight from a saved state with scripted
input on Linux (a 2.1 GHz Xeon, two cores, shared with other work),
measured with the renderer's draw calls left out so that the emulation
thread is the limit. The emulation thread's CPU time, in ticks of 10 ms
for 1,000 frames, three runs of each, two halves a run:

| | ticks for 1,000 frames | |
|---|---|---|
| Direct x86 before (integer code only) | 1,337 - 1,696 | mean 1,530 |
| the recompiler | 1,189 - 1,353 | mean 1,276 |
| Direct x86 now | 937 - 1,117 | mean 1,020 |

(The runs were taken in turn, one of each after the other; other work
on the machine took a core's worth of time during two of the three
rounds and next to none during the third, whose figures are 1,594 and
1,588, 1,353 and 1,306, 1,117 and 1,056.) The direct core takes 0.67 of
the time it took and 0.80 of the recompiler's: 1.25 times as fast as the
recompiler in a fight, where it was 1.2 times slower. Not the 1.8 to 2 times asked of it: the game's own
code is a part of the thread, the rest is the core's C code (the sound
processors, the devices).

What the floating-point state's trips cost there now, counted over the
2,200 frames: it is loaded 1,630 times a frame (3.6 million times;
every one a store before or after), and 3,550 times a frame a block calls
a transcendental instruction's helper (7.8 million times), the state
through the image and back each time. Before the table of computed jumps
was made to last, the state was loaded 4,000 times a frame.

On an integer workload (calls, loads, stores, shifts, conditional jumps)
the direct core took about 0.58 of the recompiler's time on the same host
when it was first made; that has not been measured again.

What is left, largest first:

- the transcendental instructions' helpers: the whole state goes through
  the image for one register's sake. Moving the registers a helper uses
  alone would do, if the status word can be had and set as cheaply;
- instructions that cross a page (830 a frame in the fight end a block
  with floating-point state in the host's): a direct block is of one
  page;
- the per-block budget check, which saves and restores the flags around
  it.
