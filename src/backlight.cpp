// backlight : correction du PWM de la lumière de fond (fiche 002).
// Le framebuffer KBL (Mojave) règle le rétroéclairage à la manière Kaby Lake : il écrit dans
// BLC_PWM_PCH_CTL2 (0xC8254) la valeur (maximum << 16) | niveau. Sur Gemini Lake, 0xC8254 est
// BXT_BLC_PWM_FREQ1 (la période, en comptages de l'horloge de 19,2 MHz) et le niveau se règle par
// BXT_BLC_PWM_DUTY1 (0xC8258) : le FB écrit donc une période absurde (d'où le scintillement) et le
// cycle utile n'est plus celui du niveau demandé.
// On traduit l'écriture KBL en écriture Gemini Lake (séquence i915 : bxt_enable_backlight,
// bxt_set_backlight) et on recalcule le niveau que hwGetCRTC renvoie au système.
// BSD 3-Clause, Copyright (c) 2026, 3CatSpam — comme le reste du projet (voir LICENSE).
#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <IOKit/IOLib.h>
#include "backlight.hpp"

#if __has_include(<pexpert/pexpert.h>)
#include <pexpert/pexpert.h>
#else
// Le SDK de compilation peut ne pas fournir pexpert/pexpert.h : on déclare alors nous-mêmes la
// fonction du noyau (même prototype que dans pexpert.h).
extern "C" int PE_parse_boot_argn(const char *arg, void *argp, uint32_t size);
#endif

namespace {

// Registres BXT du PWM de la lumière de fond (espace MMIO de l'IGPU : cf. le bloc « BLC » des
// despejos de glkdiag, et le désassemblage du FB KBL à 0x26880).
constexpr unsigned long kBlkCtl1  = 0xC8250;   // BXT_BLC_PWM_CTL1 : bit 31 = PWM actif
constexpr unsigned long kBlkFreq1 = 0xC8254;   // BXT_BLC_PWM_FREQ1 : période
constexpr unsigned long kBlkDuty1 = 0xC8258;   // BXT_BLC_PWM_DUTY1 : rapport de cycle
constexpr uint32_t kCtlPwmOn = 0x80000000u;    // « PWM enable » de BXT_BLC_PWM_CTL1

// Décalages dans l'objet AppleIntelFramebufferController (désassemblage du kext KBL).
constexpr size_t kOffMmio    = 0x19f8;  // uint8_t * : base MMIO connue du FB
constexpr size_t kOffEdp     = 0x1c48;  // uint8_t : le chemin traité est un eDP
constexpr size_t kOffCrtc    = 0x2b3c;  // uint32_t : le FB a un CRTC (code original, 0x2ca03)
constexpr size_t kOffLevel   = 0x2b40;  // uint32_t : niveau de rétroéclairage
constexpr size_t kOffLevel2  = 0x2b44;  // uint32_t : copie du niveau
constexpr size_t kOffMax     = 0x2b48;  // uint32_t : niveau maximum
constexpr size_t kOffPathType = 0x28;    // uint32_t dans AppleIntelDisplayPath : 3 = eDP

// Période par défaut : 19,2 MHz / 200 Hz (la valeur de intel_backlight sous Linux sur ce portable).
constexpr uint32_t kFreqDefault = 96000;
constexpr uint32_t kFreqMin = 4800;      // 4 kHz
constexpr uint32_t kFreqMax = 1920000;   // 10 Hz
constexpr unsigned kTraceMax = 50;       // lignes de trace maximum (fiches 002, critère 5)

bool backlightOn {false};                // faux avec -glkfbnopwm
uint32_t backlightFreq {kFreqDefault};
bool backlightDiag {false};
unsigned backlightTraces {0};

mach_vm_address_t orgWrite32 {0}, orgGetCRTC {0};

using Write32Fn = void (*)(void *that, unsigned long reg, unsigned int val);
using GetCRTCFn = void (*)(void *that, void *fb, void *path);

// Base MMIO de l'IGPU telle que le FB la connaît (this + 0x19f8). Peut être nulle : on ne
// touche alors à aucun registre (et on ne fait que passer l'écriture à l'original).
volatile uint8_t *fbMmio(void *that) {
    if (!that) return nullptr;
    return reinterpret_cast<volatile uint8_t *>(*reinterpret_cast<volatile uint8_t **>(static_cast<uint8_t *>(that) + kOffMmio));
}

// Lecture d'un registre BLC dans le MMIO du FB (0 si le MMIO n'est pas connu).
uint32_t fbMmioRead(void *that, unsigned long off) {
    auto mm = fbMmio(that);
    if (!mm) return 0;
    return *reinterpret_cast<volatile uint32_t *>(mm + off);
}

// WriteRegister32 : on ne touche qu'à 0xC8254 (le format KBL). Tout le reste passe à l'original.
void wWrite32(void *that, unsigned long reg, unsigned int val) {
    if (!backlightOn || reg != kBlkFreq1 || val == 0) {
        // Registre quelconque, ou 0xC8254 = 0 (DisableDisplay éteint le rétroéclairage : c'est
        // correct, on n'y touche pas).
        reinterpret_cast<Write32Fn>(orgWrite32)(that, reg, val);
        return;
    }

    const uint32_t maxv = val >> 16;   // maximum KBL
    const uint32_t lvl = val & 0xFFFF;  // niveau KBL
    const uint64_t f = backlightFreq;   // période Gemini Lake
    uint64_t duty = maxv ? static_cast<uint64_t>(lvl) * f / maxv : f;
    if (duty > f) duty = f;             // le cycle ne peut pas dépasser la période

    // i915 (bxt_enable_backlight) : on coupe le PWM (bit 31 de CTL1) avant de changer la période
    // et le cycle, sinon la dalle peut clignoter avec un cycle faux. Le FB KBL réactive le PWM
    // juste après (il écrit 0xC8250 = 0xC0000000) : on ne le rallume pas ici.
    auto mm = fbMmio(that);
    if (mm) {
        uint32_t ctl = *reinterpret_cast<volatile uint32_t *>(mm + kBlkCtl1);
        if (ctl & kCtlPwmOn)
            reinterpret_cast<Write32Fn>(orgWrite32)(that, kBlkCtl1, ctl & ~kCtlPwmOn);
    }

    // Les écritures passent par l'original (jamais par la route, pour ne pas boucler).
    reinterpret_cast<Write32Fn>(orgWrite32)(that, kBlkFreq1, static_cast<unsigned int>(f));
    reinterpret_cast<Write32Fn>(orgWrite32)(that, kBlkDuty1, static_cast<unsigned int>(duty));

    if (backlightDiag && backlightTraces < kTraceMax) {
        backlightTraces++;
        SYSLOG("glkfb", "backlight : ecriture KBL 0x%08x (max %u, niveau %u) -> FREQ1 %u, DUTY1 %u",
               static_cast<unsigned>(val), static_cast<unsigned>(maxv), static_cast<unsigned>(lvl),
               static_cast<unsigned>(f), static_cast<unsigned>(duty));
    }
}

// hwGetCRTC : le patch F lit le niveau dans DUTY1 & 0xFFFF, ce qui ne vaut pas pour le format
// KBL (et pas pour une période de 96000, qui dépasse 16 bits). On recalcule le niveau
// (DUTY1 x maximum / FREQ1) et on l'écrit aux deux endroits que le FB lit ensuite.
void wGetCRTC(void *that, void *fb, void *path) {
    reinterpret_cast<GetCRTCFn>(orgGetCRTC)(that, fb, path);
    if (!backlightOn || !that || !path) return;

    // Mêmes conditions que le code original (0x2ca03..0x2ca29) : chemin eDP (path + 0x28 == 3)
    // et eDP actif (this + 0x1c48 != 0). La condition sur this + 0x2b3c (0x2ca03) est celle du
    // code original : hors de ce cas, il ne touche pas aux niveaux et nous non plus.
    if (*reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(path) + kOffPathType) != 3) return;
    if (*reinterpret_cast<uint8_t *>(static_cast<uint8_t *>(that) + kOffEdp) == 0) return;
    if (*reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(that) + kOffCrtc) == 0) return;

    const uint32_t maxv = *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(that) + kOffMax);
    const uint32_t f = fbMmioRead(that, kBlkFreq1);
    const uint32_t dutyR = fbMmioRead(that, kBlkDuty1);
    uint32_t lvl = maxv;
    if (f && maxv) {
        uint64_t v = static_cast<uint64_t>(dutyR) * maxv / f;
        if (v > maxv) v = maxv;
        lvl = static_cast<uint32_t>(v);
    }
    *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(that) + kOffLevel) = lvl;
    *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(that) + kOffLevel2) = lvl;

    if (backlightDiag && backlightTraces < kTraceMax) {
        backlightTraces++;
        SYSLOG("glkfb", "backlight : hwGetCRTC -> niveau %u (max %u, FREQ1 %u, DUTY1 %u)",
               static_cast<unsigned>(lvl), static_cast<unsigned>(maxv),
               static_cast<unsigned>(f), static_cast<unsigned>(dutyR));
    }
}

} // namespace

// Lit les boot-args une fois, au démarrage du plugin.
void glkBacklightInit() {
    static bool done {false};
    if (done) return;
    done = true;

    backlightFreq = kFreqDefault;
    uint32_t v {0};
    if (PE_parse_boot_argn("glkfbpwm", &v, sizeof(v))) {
        if (v >= kFreqMin && v <= kFreqMax) {
            backlightFreq = v;
        } else {
            SYSLOG("glkfb", "backlight : glkfbpwm=%u hors limites (%u..%u) -> %u",
                   static_cast<unsigned>(v), static_cast<unsigned>(kFreqMin),
                   static_cast<unsigned>(kFreqMax), static_cast<unsigned>(kFreqDefault));
            backlightFreq = kFreqDefault;
        }
    }
    backlightOn = !checkKernelArgument("-glkfbnopwm");
    backlightDiag = checkKernelArgument("-glkfbdiag") && !checkKernelArgument("-glkfbnodiag");
    SYSLOG("glkfb", "backlight : correction PWM %s, FREQ1 %u",
           backlightOn ? "activee" : "desactivee (-glkfbnopwm)", static_cast<unsigned>(backlightFreq));
}

// Route les deux fonctions du FB KBL. À appeler au chargement du FB, après les patches.
void glkBacklightRoute(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
    if (!backlightOn) {
        SYSLOG("glkfb", "backlight : correction desactivee (-glkfbnopwm)");
        return;
    }

    KernelPatcher::RouteRequest reqW("__ZN31AppleIntelFramebufferController15WriteRegister32Emj", wWrite32, orgWrite32);
    patcher.clearError();
    if (patcher.routeMultipleLong(index, &reqW, 1, address, size)) {
        SYSLOG("glkfb", "backlight : route WriteRegister32 OK");
    } else {
        SYSLOG("glkfb", "backlight : route WriteRegister32 ECHEC (err %d) -> correction PWM desactivee",
               static_cast<int>(patcher.getError()));
        // Sans la route d'écriture, hwGetCRTC recalculerait un niveau à partir de registres que
        // personne n'a réécrits : on désactive toute la correction (le plugin continue, sans
        // correction et sans panique).
        backlightOn = false;
    }
    patcher.clearError();

    KernelPatcher::RouteRequest reqC("__ZN31AppleIntelFramebufferController9hwGetCRTCEP21AppleIntelFramebufferP21AppleIntelDisplayPath",
                                     wGetCRTC, orgGetCRTC);
    patcher.clearError();
    if (patcher.routeMultipleLong(index, &reqC, 1, address, size)) {
        SYSLOG("glkfb", "backlight : route hwGetCRTC OK");
    } else {
        SYSLOG("glkfb", "backlight : route hwGetCRTC ECHEC (err %d)", static_cast<int>(patcher.getError()));
    }
    patcher.clearError();
}
