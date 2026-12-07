# Vendored code

Each file is exactly as upstream released it. Nothing here is changed.

| | Version | From |
| --- | --- | --- |
| `monocypher` | 4.0.3 | https://monocypher.org/download/monocypher-4.0.3.tar.gz |
| `xxhash` | 0.8.3 | https://github.com/Cyan4973/xxHash/tree/v0.8.3 |

The SHA-512 of that archive, as [published](https://monocypher.org/download/monocypher-4.0.3.tar.gz.sha512):
`40904ada5c7ee4f7741733e38b69a30a4b0561cbffba5ffe7c2dce16136d540251ec0d9056ff606510d3b5b708fb8a40db7e0870d4a0b2dc17ba2bfb880f8965`

To check, run `shasum -a 256 -c SHA256SUMS` in this folder and compare the list with upstream's own files
(`src/` and `src/optional/` in the archive).

libomc gives Monocypher's functions its own names and adds a stricter signature check, both outside this
folder: `src/crypto.h`, `src/crypto.c`. A new version of Monocypher with a new function needs a line in
`src/crypto.h`.
