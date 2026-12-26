/* Brawl P+ (RSBE01, P+ 3.2.1b) guest-memory addresses and offsets: bare facts about the game, for any
 * implementation of the profile's readers (src/gpl/brawl_pplus0_ram.c is one).
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_BRAWL_PPLUS0_ADDR_H
#define OMC_BRAWL_PPLUS0_ADDR_H

#define OMC_BPP0_GLOBAL 0x805A00E0u         /* gfGameGlobal*: +0x08 gmGlobalModeMelee*, +0x1C set rule */
#define OMC_BPP0_MODE_INIT 0x08u            /* gmGlobalModeMelee: init block */
#define OMC_BPP0_MODE_TEAMS 0x13u           /*   u8, nonzero = teams */
#define OMC_BPP0_MODE_TIMER 0x20u           /*   s32, > 0 = a timed match */
#define OMC_BPP0_MODE_HAZARDS 0x29u         /*   bit 0x20 = hazards off */
#define OMC_BPP0_MODE_ITEMS 0x30u           /*   item switch */
#define OMC_BPP0_MODE_PLAYERS 0x98u         /*   player init data, 4 x 0x5C: +0 fighter, +1 state (0 human, */
#define OMC_BPP0_MODE_PLAYER_SIZE 0x5Cu     /*   1 CPU, 3 none), +4 stocks, +5 costume, +0x0B team, +0x26 handicap */
#define OMC_BPP0_PAD_CONFIG 0x805B7480u     /* pad layouts; +0xB5 the player-to-pad map, 4 bytes */
#define OMC_BPP0_CODE_MENU 0x804E0000u      /* P+'s Code Menu lines (pf/menu3/dnet.cmnu) */
#define OMC_BPP0_CODE_MENU_BYTES 0x2520u
#define OMC_BPP0_GAME_FRAME 0x901812A0u     /* +0x04 game frame, +0x0C frame delta, +0x14 persistent frame */
#define OMC_BPP0_OBJECT_SERIAL 0x8059C668u
#define OMC_BPP0_TASK_SCHEDULER 0x805A0068u
#define OMC_BPP0_HEAP_INFOS 0x80494958u
#define OMC_BPP0_FIGHTER_CTOR 0x80585540u
#define OMC_BPP0_FIGHTER_VARIABLES 0x935F0000u
#define OMC_BPP0_APPLICATION 0x8059FFACu    /* gfApplication*: +0x100 application frame */
#define OMC_BPP0_RNG_DEFAULT 0x805A00BCu    /* the game's three random number states */
#define OMC_BPP0_RNG_OTHER 0x805A0424u
#define OMC_BPP0_RNG_LIBC 0x8059FF58u
#define OMC_BPP0_STAGE 0x80B8A428u          /* stMelee*: +0x1B4 the four start points */
#define OMC_BPP0_STAGE_STARTS 0x1B4u
#define OMC_BPP0_RULE_ROOT 0x805A0060u      /* -> +4 -> +0x54 the match's rule object: +0x74 game set, +0xE0 timer */
#define OMC_BPP0_FT_ENTRIES 0x80624780u     /* {ftEntry* entries, count}; entries 0x244 apart: +0x04 id (-1 freed), */
#define OMC_BPP0_FT_ENTRY_SIZE 0x244u       /* +0x0A instance, +0x28 owner, +0x34 + 8k fighters, +0x58 player */

#endif
