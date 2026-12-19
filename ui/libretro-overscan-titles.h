/*
 * Titles that draw a smaller picture inside the frame they present, with black
 * bars around it, by the Title ID in their certificate (one per release),
 * their IDs taken from xemu's xdb by name. Crop Overscan's Auto
 * crops these. Most draw 448 lines in 480 (OVERSCAN_448); a few also leave
 * bars at the sides, each with its own rule. The games are the ones testers
 * found to have them (NNshi). Sorted, for bsearch.
 */

#ifndef LIBRETRO_OVERSCAN_TITLES_H
#define LIBRETRO_OVERSCAN_TITLES_H

#include <stdint.h>

/* Taken off each side: x of every width columns at the left and at the
 * right, y of every height lines at the top and at the bottom */
typedef struct LibretroOverscanTitle {
    uint32_t title_id;
    uint16_t x, width, y, height;
} LibretroOverscanTitle;

#define OVERSCAN_448(id) { id, 0, 640, 16, 480 }

static const LibretroOverscanTitle libretro_overscan_titles[] = {
    /* Genma Onimusha, about 597x448 in 640x480 (22 columns left, 21 right;
     * NNshi) */
    { 0x43430001, 21, 640, 16, 480 },
    { 0x43430006, 21, 640, 16, 480 },
    /* The Lord of the Rings: The Return of the King, 576x448 in 640x480 */
    { 0x4541003E, 32, 640, 16, 480 },
    OVERSCAN_448(0x4541005B), /* Burnout 3: Takedown */
    OVERSCAN_448(0x45410076), /* Burnout Revenge */
    OVERSCAN_448(0x45410081), /* Burnout Revenge */
    OVERSCAN_448(0x4947002B), /* Panzer Dragoon Orta */
    OVERSCAN_448(0x49500008), /* Fallout: Brotherhood of Steel */
    OVERSCAN_448(0x4950000A), /* Baldur's Gate: Dark Alliance II */
    OVERSCAN_448(0x49580001), /* The Bard's Tale */
    /* Triangle Again 2, 640x448 in 720x480 */
    { 0x4B4B0002, 40, 720, 16, 480 },
    /* World Soccer Winning Eleven 8 International, 630x442 in 640x480
     * (NNshi) */
    { 0x4B4E0027, 5, 640, 19, 480 },
    OVERSCAN_448(0x4B4F0003), /* Dynasty Warriors 3 */
    OVERSCAN_448(0x4B4F0004), /* Dynasty Warriors 4 */
    OVERSCAN_448(0x4B4F0007), /* Dynasty Warriors 5 */
    /* Phantom Dust, 592x456 in 640x480 (and its Taikenban) */
    { 0x4D530046, 24, 640, 12, 480 },
    { 0x4D53007D, 24, 640, 12, 480 },
    OVERSCAN_448(0x4E4D0003), /* Soulcalibur II */
    OVERSCAN_448(0x4E4D0008), /* R: Racing Evolution */
    OVERSCAN_448(0x4E4D0009), /* Breakdown */
    OVERSCAN_448(0x53450007), /* Panzer Dragoon Orta */
    OVERSCAN_448(0x53500001), /* Combat Elite: WWII Paratroopers */
    OVERSCAN_448(0x564E0006), /* Baldur's Gate: Dark Alliance */
    OVERSCAN_448(0x5655001A), /* Baldur's Gate: Dark Alliance */
};

#endif
