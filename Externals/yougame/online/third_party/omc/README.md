# libomc's room relay

`room_relay.c` and the headers it needs, copied from YouGame's libomc
(https://github.com/yougame-co/omc, `src/room_relay.c` and `include/omc/`, commit b968c57).
MIT OR Apache-2.0, the licences beside this file. Only `room_relay.c` is compiled here: the match
carries a match over the room's socket when its direct link fails, on the same wire as Orca's.
Local change in omc_rr_frame keeps a live relay through a restart welcome with an incomplete roster.
To update, preserve that change if still needed, copy the same files from a newer libomc commit and change the commit above.
