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
RAM for that access, right now; it is dropped when the soft TLB drops its
entries and made read-only when the soft TLB traps writes again (a device
took the dirty bits, code was translated from the page). Every other
access - a device register, a clean page, RAM the renderer or the audio
processor watches, a page fault of the guest's - leaves the block at that
instruction, which a one-instruction TCG block runs. An instruction that
does this three times (a device access: once) ends its blocks from then
on, and TCG translates from there.

TCG also runs what the translator does not take: x87, MMX and SSE, string
instructions, DIV and IDIV, anything privileged, far control transfers,
16-bit addressing, and code outside 32-bit flat ring 0 protected mode.

## What is checked, and what is not

- `libretro/tests/test-xd-translate.py`: about 2,500 instruction sequences,
  each run from the same registers, flags and memory by the processor
  itself (in 32-bit compatibility mode) and as the block made of it;
  registers, flags, the next address and all of memory must match, also
  when the block is asked to leave before it starts. x86-64 Linux.
- `libretro/tests/test-xd-host.py`: the mirror, and its protection by
  another thread while the CPU thread maps (also under ThreadSanitizer).
- `libretro/tests/run.sh`: `rom/direct-core.asm` (aliases, remapping, page
  faults, rewritten code, wrapping addresses, with paging on) and the CPU
  test ROMs, each under both cores with CPU Boost on and off: the same RAM
  and sound, and blocks did run directly.

Not checked: any game. The Windows path (placeholders, a vectored
exception handler) is built but has not been run; CI runs the Windows core
under Wine through the same `run.sh` stanza. The renderer's use of guest
RAM as a Vulkan buffer has not been run with the RAM this core allocates
(shared memory instead of anonymous memory).

## Speed

On an integer workload (calls, loads, stores, shifts, conditional jumps;
2,000 frames, three runs each) the direct core takes 8.2-8.4 s where the
recompiler takes 14.1-14.6 s on the same host, about 1.75 times as fast.
Code that is mostly x87 or SSE is still the recompiler's and gains little.

What is left, largest first as far as reading the code tells (not
measured): x87/MMX/SSE run directly with their state kept in the host's
between blocks; returns predicted instead of looked up; string
instructions; the per-block budget check, which now saves and restores
the flags around it.
