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
