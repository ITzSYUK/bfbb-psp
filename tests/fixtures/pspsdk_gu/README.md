Host regression inputs from PSPSDK, commit
`2e06f7c156a23129ed5748d6c5f790c27370b6c5`:
https://github.com/pspdev/pspsdk/tree/2e06f7c156a23129ed5748d6c5f790c27370b6c5/src/gu

The `sceGu*.c` files are unmodified BSD-licensed upstream sources. See LICENSE.
`guInternal.h` is a small, independent host fixture exposing just the fields and
commands used by these emitters. It is not the installed SDK header.

Production uses the existing PSPDEV v20261001 libpspgu.a, not these copies.
Its DrawArray/GetMemory/FinishId/Start/EndObject instruction sequences were
checked with the installed psp-objdump; evidence is in reports/ge-submission-20261205/.
The newer upstream clear uses the scissor extent; installed clear uses display
extent. Both complete vertex writes before DrawArray, which is the tested invariant.
No installed toolchain or external/ source is changed.
