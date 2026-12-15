# Troubleshooting

## Check that the plugin loaded

```bash
kextstat | grep GLKFBPatch
log show --last boot --predicate 'senderImagePath CONTAINS "GLKFBPatch"' --style compact
```

Expected lines:
- `7/7 patches appliques`: all display patches matched.
- `patchs utilisateur : ... onProcLoad -> 0`: the user-space patches (compiler family, BMI2 rewrites) are registered.
- `user_trap route : emulation BMI2 active`.

## BMI2 statistics

```bash
sysctl debug.glkfb_bmi2
```

Shows the total number of emulated instructions and the hottest sites with their process. A site that stays hot after an update of the drivers means the native rewrites no longer match: regenerate them (see [bmi2.md](bmi2.md)).

## Black screen at boot

- Make sure `-glkfbnosnoop` is **not** set.
- Boot once without `-glkfbaccel`: if the desktop appears, the display patches work and the problem is on the acceleration side.
- Boot with `-v` and look for a panic, or read `/Library/Logs/DiagnosticReports/*.panic` from the next good boot.

## Missing or broken pixels in apps

- Check `-glkfbigc` and `-glkfbnohash` are set.
- Clear the shader caches (Metal and OpenGL) after changing these boot-args, then reboot.

## Collecting a full diagnostic

Add `-glkfbdiag` for one boot. The plugin writes a trace, register dumps and the IORegistry to `/var/log/glkfb-<boot id>-*`. Remove it afterwards: it costs time at boot and disk space.

## On-demand dump (`debug.glkfb.dump`)

With `-glkfbdiag`, the plugin registers the sysctl `debug.glkfb.dump`:

```bash
sudo sysctl -w debug.glkfb.dump=1     # asks for a dump
sysctl debug.glkfb.dump                # number of manual dumps done so far
```

Writing an integer greater than zero schedules a complete dump in `/var/log/glkfb-<boot id>-m<N>-regs.txt`: the same content as a `DFull` step, plus the PSR, GAMA and AMOSTRA sections. The dump runs in a kernel thread (never in the context of the sysctl call) and takes well under a second, so a black screen and a working screen can be compared in the same boot.

- Only root can write it: a normal user gets `Operation not permitted`.
- A write while another dump is running is ignored (there is a line in the system log).
- Zero and negative values are ignored, they do not produce any dump.
- Without `-glkfbdiag` the sysctl does not exist at all.

## New sections in the register dumps

The `-regs.txt` files of the `DFull` steps, and the manual dumps, contain three more sections:

| Section | Content |
|---|---|
| `PSR` | The PSR (panel self refresh) registers of the EDP transcoder: `EDP_PSR_CTL`, `EDP_PSR_AUX_CTL`, `EDP_PSR_STATUS`, `EDP_PSR_PERF_CNT`, `EDP_PSR_DEBUG`, `PSR2_CTL`, `PSR2_STATUS`, `EDP_PSR_IMR`, `EDP_PSR_IIR`. Decoded: PSR enabled (CTL bit 31), state (STATUS bits 31:29, i915 names), SRD entry count (PERF_CNT). |
| `GAMA` | `GAMMA_MODE_A` (mode: 0 = 8-bit legacy, 1 = 10-bit precision, 2 = split, 3 = 12-bit interpolated), `PLANE_COLOR_CTL_1_A`, `CSC_MODE_A`, `PIPE_BOTTOM_COLOR_A`, the 256 entries of the legacy table (`0x4A000`) and the precision table, read through `PREC_PAL_INDEX_A` / `PREC_PAL_DATA_A` (auto-increment). Summary: minimum, maximum, entries 0, 1/4, 1/2, 3/4 and last, plus the line `GAMA PRETA` when every entry is zero. `PREC_PAL_INDEX_A` is saved and restored: its value before and after the read is in the file. |
| `AMOSTRA` | 64 pixels of the displayed surface (8x8 grid), each one translated through the GGTT PTE and read from the single 4 KB page that holds it. Summary: number of black pixels (`0x000000`, high byte ignored), average R, G and B, plus the line `IMAGEM PRETA NA MEMORIA` when the 64 pixels are black. A disabled plane, an unsupported pixel format or an invalid PTE is reported in the file, never a panic. |

The X-tiled surfaces are read tile by tile (512 bytes x 8 rows); Y-tiled surfaces are not sampled.

The sample shows what the **CPU** reads in the framebuffer memory. If a fence is active (tiled memory), the
display engine can read something else: compare with the `FENCES` section of the same file, and with the
`shot.bin` / `shotphys.bin` captures.

## An app quits with a "needs AVX" alert

The app requires AVX (or AVX-512 / BMI1), which Gemini Lake does not have. See [cpu.md](cpu.md).
