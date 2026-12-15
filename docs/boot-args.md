# Boot-args

## Recommended

```
-glkfbaccel -glkfbigc -glkfbwa64 -glkfbnohash
```

## Main switches

| Boot-arg | Effect |
|---|---|
| `-glkfbaccel` | Allow GPU acceleration (Kaby Lake accelerator on Gemini Lake). Without it, macOS runs unaccelerated. |
| `-glkfbigc` | Metal shader compiler targets Gemini Lake (64-bit integer emulation, Gen9 LP code). Needed for correct Metal rendering. |
| `-glkfbgl` | Same compiler fix in the OpenGL driver. |
| `-glkfbwa64` | Workaround table: no native 64-bit integer instructions. |
| `-glkfbnohash` | Workaround table: drop the compressed-resource hash modes (fixes missing pixel blocks). |
| `-glkfboff` | Disable the plugin entirely. |

## Turning default fixes off (testing)

| Boot-arg | Effect |
|---|---|
| `-glkfbnosnoop` | No cache snooping fix (black screen about one boot in two). |
| `-glkfbnotopo` | No GT1 topology / frequency fix. |
| `-glkfbnodbuffix` | No display buffer fix in `uninitDisplayEngine`. |
| `-glkfbnobmi2` | No BMI2 emulation (WindowServer crashes). |
| `-glkfbnonative` | No BMI2 native rewrites (emulation only). |
| `-glkfbnoavxalert` | AVX detector logs only, no alert. |
| `-glkfbnopwm` | No backlight correction: the Kaby Lake backlight registers are left as they are (patch H off). |

## Backlight

| Boot-arg | Effect |
|---|---|
| (none) | Backlight correction on: the Kaby Lake write to `0xC8254` is translated into the Gemini Lake `FREQ1` / `DUTY1` registers (period 96000 counts, i.e. 200 Hz). |
| `glkfbpwm=<counts>` | Backlight PWM period, in counts of the 19.2 MHz clock. Only 4800 to 1920000 (4 kHz to 10 Hz) is accepted; anything else is logged and 96000 is used. |

Do **not** use `glkfbpwm` (nor `-glkfbnopwm`) together with WhateverGreen's `-igfxblr` / `max-backlight-freq`:
WhateverGreen then programs the backlight registers itself, and the two would fight over
`BXT_BLC_PWM_FREQ1` / `BXT_BLC_PWM_DUTY1`.

The correction is only in place if the display patch **E** (`hwSetBacklight`) was applied and both
routes were installed; when it is not, the log says `backlight : correction PWM inactive` and the
backlight registers keep the Kaby Lake values.

## Preemption

| Boot-arg | Effect |
|---|---|
| (none) | Preemption off. |
| `-glkfbpreempt` | Keep Apple's default (preemption on). |
| `-glkfbpreemptcmd` | Preemption between commands only, as i915 on Gemini Lake. |

## Experiments

| Boot-arg | Effect |
|---|---|
| `-glkfbwaa64` | Also set `WaOCLDisableA64Messages`. |
| `-glkfbnorc` | Disable render compression. |
| `-glkfbeu10` | Report 10 EUs instead of 12 to user space. |
| `-glkfbcaps3d` | Cap 3D thread counts reported to user space. |
| `-glkfbrpcs` | Per-context power state: request both subslices. |
| `-glkfbrpcseu` | With `-glkfbrpcs`: also EU min 8 (broke contexts in tests). |

## Diagnostics

| Boot-arg | Effect |
|---|---|
| `-glkfbdiag` | Enable tracing and timed hardware dumps to `/var/log/glkfb-*` (off by default). Also registers the sysctl `debug.glkfb.dump` (on-demand dump, write only by root). |
| `-glkfbnodiag` | Minimal mode: only the cache snooping fix on the accelerator side. |
| `-glkfbnoshot` | With `-glkfbdiag`: no framebuffer captures (16 MB each). |
| `-glkfbdbuf`, `-glkfblinear`, `-glkfbcycle` | Display engine experiments (with `-glkfbdiag`). |
| `-glkfbdbg`, `-glkfbbeta` | Standard Lilu debug / beta switches for this plugin. |

The register dumps of the `DFull` steps also contain the PSR, GAMA and AMOSTRA sections, and the sysctl
`debug.glkfb.dump` asks for one of these dumps at any moment (see [troubleshooting.md](troubleshooting.md)).
