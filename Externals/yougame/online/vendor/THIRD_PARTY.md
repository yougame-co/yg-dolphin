The Windows direct-link helper (yougame-links.exe, native/link) includes libjuice 1.7.4
(MPL-2.0) and Monocypher 4.0.2 (BSD-2-Clause, or CC0 at the recipient's choice). libjuice is
modified: native/link/patch-libjuice.cmake adds a relay-only mode and a fixed ICE role, and the
modified libjuice source files are distributed in this licenses directory as
libjuice-1.7.4-yougame-source/ (MPL-2.0 section 3.2). Monocypher is unmodified.

Exact source archives, SHA-256 verified by native/link/CMakeLists.txt and the build script:
- https://github.com/paullouisageneau/libjuice/archive/refs/tags/v1.7.4.tar.gz
  (95c088862aa1b88b73d62aa99577135010eb768fcafb252d13aa85a8515ef798)
- https://github.com/LoupVaillant/Monocypher/archive/refs/tags/4.0.2.tar.gz
  (bc1ca30b1b2654e4e7daf2492c0d204200e55137f23fda6b7142fd7d523bd6b4)
