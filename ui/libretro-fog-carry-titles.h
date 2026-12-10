/*
 * Titles that need Fog Carryover (the fog value a vertex program leaves,
 * carried over to the next draw), by the Title ID in their certificate (one
 * per release), their IDs taken from xemu's xdb by name. Fog Carryover's
 * Auto turns it on for these only: it runs each vertex program on the CPU
 * after every draw, which costs speed in games with many draws (PGR). The
 * games are the ones testers found to need it (NNshi). Sorted, for bsearch.
 */

#ifndef LIBRETRO_FOG_CARRY_TITLES_H
#define LIBRETRO_FOG_CARRY_TITLES_H

#include <stdint.h>

static const uint32_t libretro_fog_carry_titles[] = {
    0x41560005, /* Blade II */
    0x4156004F, /* American Chopper 2: Full Throttle */
    0x434D005B, /* Sensible Soccer 2006 */
    0x45410001, /* Madden NFL 2002 */
    0x4541000B, /* 2002 FIFA World Cup */
    0x45410019, /* Madden NFL 2003 */
    0x45410036, /* Madden NFL 2004 */
    0x4541003B, /* FIFA Football 2004 */
    0x4541004A, /* UEFA Euro 2004: Portugal */
    0x4541004D, /* Madden NFL 2005 */
    0x4541004E, /* FIFA Soccer 2005 */
    0x4541006A, /* FIFA Soccer 2005 */
    0x45410075, /* Madden NFL 06 */
    0x4541009F, /* Madden NFL 07 */
    0x454100A8, /* Madden NFL 07 */
    0x454100AC, /* Madden NFL 08 */
    0x4541023B, /* Madden NFL 09 */
};

#endif
