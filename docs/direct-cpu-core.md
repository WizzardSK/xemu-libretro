# The Direct x86 CPU core

Core Options > System > CPU Core (Restart) > Direct x86 (Experimental), on
x86-64 Linux and Windows. The recompiler (TCG) is the default and runs
exactly as before when it is selected: the direct core's hooks are behind
one flag that is then never set, and the machine's RAM is allocated as it
always was.

## What it is

The guest is x86-32 and so is the host. A block the direct core takes is
the guest's own instructions, re-encoded for 64-bit mode
(`target/i386/direct/xd-translate.c`):

- the guest's registers are the host's (ESP in R12), its flags the host's
  flags, for as long as direct blocks run one after the other;
- a memory operand is the host address of the guest's. Guest memory is
  mapped a second time, by the host's MMU, in 4 GiB of address space of its
  own (the mirror, `target/i386/direct/xd-host.c`): no soft TLB lookup;
- a direct block is a TranslationBlock like TCG's (`accel/tcg/xd-glue.c`):
  found, chained, invalidated and counted off the instruction budget the
  same way, so the Xbox's time and everything timed by it are the same
  under both cores.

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

A return or any other computed jump looks its target up in a table of
the direct blocks entered that way (64,000 entries, keyed by the address
and by the form of the CPU state's flags the block was made for - the
processor mode, the FPU's lazy-switching bits) and jumps to its code;
failing that, once the registers are stored, in a second table of the
recompiler's blocks entered from direct ones; failing that it asks the
recompiler's lookup, which fills them in. Both are forgotten whenever a
block is invalidated.

TCG also runs what the translator does not take: x87, MMX and SSE, string
instructions, DIV and IDIV, anything privileged, far control transfers,
16-bit addressing, and code outside 32-bit flat ring 0 protected mode. A
block is direct from its first instruction to its jump or not at all: one
that stopped at such an instruction would hand the guest's registers over
to TCG and take them back every time it ran. For the same reason a direct
block that keeps leaving for a TCG block (64 times within 128,000 guest
instructions) is given to TCG as well, and so on backwards, until the
code that runs together is of one kind: around floating-point code the
recompiler runs the loop, around integer code the direct core does.

Flags an instruction leaves undefined (OF after a shift by more than one,
for example) are the host processor's in a direct block and QEMU's in a
TCG block.

## What is checked, and what is not

- `libretro/tests/test-xd-translate.py`: about 2,500 instruction sequences,
  each run from the same registers, flags and memory by the processor
  itself (in 32-bit compatibility mode) and as the block made of it;
  registers, flags, the next address and all of memory must match, also
  when the block is asked to leave before it starts. x86-64 Linux.
- `libretro/tests/test-xd-host.py`: the mirror, and its protection by
  another thread while the CPU thread maps (also under ThreadSanitizer).
- `libretro/tests/run.sh`: `rom/direct-core.asm` (aliases, remapping, TLB
  flushes, page faults and the flags they are taken with, rewritten code,
  wrapping addresses, with paging on) and the CPU test ROMs, each under
  both cores with CPU Boost on and off: the same RAM and sound, and blocks
  did run directly. A guest that reloads CR3 2,000 times has its pages
  mapped once (the first version of this core mapped them 2,000 times,
  a fault each).

`libretro/tests/test-xd-host-win.c` is the mirror's test on Windows:
pages shown to read and then to write, protected and written again, the
page between two mapped pages, unmapping and flushing, with no mapping
refused and no other page lost. `run.sh` builds and runs it wherever it
tests the DLL (natively, and under Wine in CI).

Dead or Alive 3 has been run on Linux from power-on to its menus (4,500
frames with scripted input, OpenGL on a software rasteriser). The Windows
path (placeholders, a vectored exception handler) is built but has not
been run by its author; CI runs the Windows core under Wine through the
same `run.sh` stanza. The renderer's use of guest RAM as a Vulkan buffer
has not been run with the RAM this core allocates (shared memory instead
of anonymous memory).

## Speed

On an integer workload (calls, loads, stores, shifts, conditional jumps)
the direct core takes about 0.58 of the recompiler's time on the same
host. On a workload that mixes x87 into every loop it takes the same
time as the recompiler; on a guest that flushes its TLB 100 times a frame
with 1,024 pages in use, the same.

Dead or Alive 3, power-on to the menus, 4,500 frames with scripted input
on Linux, measured with the renderer's draw calls left out so that the
emulation thread is the limit (with a software rasteriser drawing, both
cores take the rasteriser's time): 48.5 s under the direct core, 48.6 s
under the recompiler; the emulation thread's CPU time 44.6 s and 44.5 s.
The same. A profile of that thread under the direct core says why:

| where | share |
|---|---|
| the core's C code: the sound processors' emulation, devices, the game's patches | 44% |
| the recompiler's blocks (floating point and what goes with it) | 25% |
| the sound processors' own translated code | 18% |
| direct blocks | 7% |
| the C library and the dynamic linker | 6% |

The game's own code is a third of the thread, and the direct core runs
the smaller part of that third. Until it runs x87, MMX and SSE directly
it cannot be faster than the recompiler in this game, and when it does,
the most it can take off the thread is the better part of the 25%.

What made both cores 1.4 times as fast in the same measurement is not
the direct core's: Direct3D's delay loop, 38% of the thread before, run
many iterations at a time (`xd_countdown` here, `xemu_countdown_candidate`
in the recompiler with CPU Boost).

What is left, largest first: x87/MMX/SSE run directly with their state
kept in the host's between blocks; string instructions; the per-block
budget check, which saves and restores the flags around it.
