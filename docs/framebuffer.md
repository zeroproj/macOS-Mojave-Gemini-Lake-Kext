# Framebuffer: patches A to G, and H (backlight)

macOS drives the display with `AppleIntelKBLGraphicsFramebuffer` (Kaby Lake). Gemini Lake's display engine (display version 10, "Gen9 LP") is close to Kaby Lake's but differs in clocks, PLLs, power wells and backlight registers. The firmware (GOP) has already set up the panel at boot, so the safest approach is to **keep what the firmware did** and stop the Kaby Lake driver from reprogramming the parts that differ.

The framebuffer kext is not in the prelinked kernel on 10.14, so OpenCore's `Kernel > Patch` cannot reach it. GLKFBPatch applies the patches when kextd loads the kext. Each pattern is unique in the binary and is checked at load; the log says `7/7 patches appliques` when all match.

| Patch | Function | Change | Why |
|---|---|---|---|
| A | `initDisplayEngine` | Skip LCPLL, CDCLK and DPLL setup | Gemini Lake has no LCPLL and uses a different CDCLK/PLL scheme (i915 `bxt_display_core_init`). The firmware already configured them. |
| B | `paramsClockCompare` | Always report "equal" | Prevents a full clock reprogram on the first modeset; the GOP mode is kept. |
| C | `paramsFbCompare` | Ignore the CDCLK field | Same reason: CDCLK decoding differs on Gemini Lake. |
| D | `hwSetPowerWellState` | Write `PWR_WELL_CTL2` only, plus the AUX A well | Gemini Lake's power well layout differs (i915 `glk_power_wells`). |
| E | `hwSetBacklight` | Use the Gemini Lake PWM frequency / duty registers | Kaby Lake's backlight registers do not exist on Gemini Lake. |
| F | `hwGetCRTC` | Read the duty cycle from the Gemini Lake register | Matches E. |
| G | `hwInitializeCState` | Return immediately | Skips the Kaby Lake display C-state / DMC setup. The firmware's DMC, if any, is kept. |
| H | `WriteRegister32` / `hwGetCRTC` | Translate the backlight write to the Gemini Lake format, and recompute the level that is read back | The Kaby Lake driver writes the backlight level in `BLC_PWM_PCH_CTL2` (`0xC8254`) as `(max << 16) | level`. On Gemini Lake, `0xC8254` is `BXT_BLC_PWM_FREQ1` (the period) and the level is set through `BXT_BLC_PWM_DUTY1` (`0xC8258`), so the write has to be translated (i915 `bxt_enable_backlight` / `bxt_set_backlight`). Off with `-glkfbnopwm`. |

Boot-arg `-nodisplaysleepDC6` (WhateverGreen) is also recommended: deep display power states are not handled yet.

Patch H is not a byte pattern but a route (`WriteRegister32` and `hwGetCRTC` of the Kaby Lake framebuffer), so it is not part of the `7/7 patches appliques` count: the log says `backlight : route WriteRegister32 OK` and `backlight : route hwGetCRTC OK` when it is in place. It is off with `-glkfbnopwm`, and its PWM period can be set with `glkfbpwm=<counts>` (see [boot-args.md](boot-args.md)).

H only corrects the backlight if patch **E** was applied and both routes were installed; otherwise the log says `backlight : correction PWM inactive` (with the reason) and the Kaby Lake driver writes the backlight registers as it did before. While H translates a backlight write, it also puts the PWM back on (`BXT_BLC_PWM_CTL1`) after the frequency and the duty cycle have been written, because the Kaby Lake driver never re-enables it itself.

## Display buffer (DBUF)

`uninitDisplayEngine` can turn off the display buffer power request, which blanks the panel on Gemini Lake. GLKFBPatch turns it back on right after the call (on by default, `-glkfbnodbuffix` to disable).

## Known limits

- **Sleep / wake**: on wake, the full `initDisplayEngine` path runs again and writes values Gemini Lake rejects. Fixing it needs a port of the GLK display init sequence.
- **External display**: the Kaby Lake PLL writes would break the Gemini Lake PHY on port B. Not handled yet.
