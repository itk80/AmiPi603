# Files inherited unchanged from Emu68

These files are included unchanged from Emu68 commit `61a61f712abb3f0d62d1ccc544afc74f22134bca`. Each was compared byte for byte with that commit; the SHA-256 values are listed below. The files are not relicensed as original AmiPi603 code. See NOTICE, the AROS Public License and PiStorm MIT text in licenses/.

PiStorm FPGA provenance is established by exact equality to upstream Emu68's distributed compressed images, not by a claim that they were rebuilt here. The PiStorm MIT text matches the local PiStorm repository's LICENSE (revision `88937a623bb71e849c596c86bece4649d815f8e8`).

| Public file | Bytes | SHA-256 |
|---|---:|---|
| `firmware/include/lists.h` | 8731 | `8052774c679f70c999dfae47c1d09d4ff06bad504bca06ba7515fcccde1deeed` |
| `firmware/include/nodes.h` | 234 | `940f4fe32f8879a40d89d1eae10c4cb4de8a0e7e6211740f88ff6cd60ed0d8c7` |
| `firmware/src/raspi/topaz.c` | 13468 | `3da9ecd0237dcabf76d6e63da5fab8daf24532b939c0d49e27333a46d5064908` |
| `firmware/src/tlsf.c` | 22762 | `0ad14193be281bba34fa4e2ef3abb492d905d13f8409f308640dc778a957ac05` |
| `firmware/examples/Buddha/topaz.c` | 13468 | `3da9ecd0237dcabf76d6e63da5fab8daf24532b939c0d49e27333a46d5064908` |
| `firmware/firmware/pistorm/firmware_ps16.bin.gz` | 33328 | `1e7ef83b84b8dd71915e222a151e21eacc38d7c17ee340591d48d20286645191` |
| `firmware/firmware/pistorm/firmware_ps32.bin.gz` | 44256 | `57e3a13bf452b57a7eddcbeb0685e5a6c21ec310d0ef466dc02c37d2a1d71222` |
| `firmware/firmware/pistorm/firmware_ps32_new.bin.gz` | 321479 | `ab9474500179940bf6a606beba9b111ec4a26fdd3c9db69cfe1533a095fe77e0` |

## Raspberry Pi 5

The BCM2712 FPGA image is proprietary. See [Claude Schwarz’s licence](../firmware/firmware/pistorm/firmware_ps32_bcm2712.LICENSE.txt) next to the image. Licence source: [Emu68 commit 74d2650](https://github.com/michalsc/Emu68/blob/74d2650b802c514b210a97b69e1f47ddef2e333b/firmware/pistorm/firmware_ps32_bcm2712.LICENSE.txt).

These files come unchanged from the Raspberry Pi 5 (BCM2712) port of Emu68 by Claude Schwarz: the Pi 5 SD driver for AmigaOS and the PiStorm32-lite FPGA image for the Pi 5 (Claude Schwarz, commit `e76fe62c`). Each was compared byte for byte with the author's repository. As with the other FPGA images, provenance is established by exact equality, not by a rebuild here.

| Public file | Bytes | SHA-256 |
|---|---:|---|
| `firmware/src/boards/brcm-emmc-bcm2712.device.h` | 101566 | `d038ed44665bbe26b1231f67457b38bd2f03e183fa16e34a1568154b27bc1dc3` |
| `firmware/firmware/pistorm/firmware_ps32_bcm2712.bin.gz` | 341371 | `ccb08db7ac6fe15ef54ef2207062621e19964f4e75e4a18867b83ffdaf182857` |
