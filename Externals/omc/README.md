# libomc

Reference library and conformance kit for the Open Match Contract (OMC): two different builds of the
same game play one match together. Each build keeps its own engine and its own rollback; they agree
only on the match.

**Status: v0.** The packets are frozen; the C functions may still change. Two different builds of one
Brawl mod have played full matches together through it, between two PCs, with every checkpoint equal.

- [Add it to your build](docs/INTEGRATE.md)
- [The match record format](docs/OMR.md)
- [The conformance kit](docs/HARNESS.md)
- [The packets](docs/WIRE.md)
- [Meeting through a matchmaker](docs/MATCHMAKER.md), and [the relay](docs/RELAY.md) when no direct path opens
- [Joint pool for Dolphin forks](kits/dolphin/README.md#joint-pool) and [host race checks](kit-mm/README.md#joint-pool)
- [Player identity and signed results](docs/IDENTITY.md)

```
cmake -B build && cmake --build build && ctest --test-dir build
build/omc diff expected.omr got.omr
build/omc kit your-adapter match.omr
```

No server, account or other project is needed to use any of it.

Licensed under MIT or Apache-2.0, at your option. `third_party/xxhash` is BSD-2-Clause,
`third_party/monocypher` BSD-2-Clause or CC0. Both are [unmodified releases](third_party/README.md).
