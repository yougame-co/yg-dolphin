# Third-party code in this bundle

- `vendor/libjuice/`: libjuice 1.7.4 (MPL-2.0, its `LICENSE` beside it), from
  https://github.com/paullouisageneau/libjuice/archive/refs/tags/v1.7.4.tar.gz
  (SHA-256 95c088862aa1b88b73d62aa99577135010eb768fcafb252d13aa85a8515ef798). Modified by
  `vendor/patch-libjuice.cmake` (a relay-only mode and a fixed ICE role); the modified files are
  these sources (MPL-2.0 section 3.2).
- `third_party/monocypher/`: Monocypher 4.0.2, unmodified (BSD-2-Clause, or CC0 at your choice;
  `LICENSE.md` beside it).
- `third_party/omc/`: libomc's room relay (`room_relay.c` and the headers it needs), with a restart fix
  (MIT OR Apache-2.0, both licences beside it; the commit is in its `README.md`).
- `vendor/link/`: YouGame's direct-link code, MIT like the rest of this library.
