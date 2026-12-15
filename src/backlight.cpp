// backlight : correction du PWM de la lumière de fond (fiche 002).
// Le framebuffer KBL (Mojave) règle le rétroéclairage à la manière Kaby Lake : il écrit dans
// BLC_PWM_PCH_CTL2 (0xC8254) la valeur (maximum << 16) | niveau. Sur Gemini Lake, 0xC8254 est
// BXT_BLC_PWM_FREQ1 (la période, en comptages de l'horloge de 19,2 MHz) et le niveau se règle par
// BXT_BLC_PWM_DUTY1 (0xC8258) : le FB écrit donc une période absurde (d'où le scintillement) et le
// cycle utile n'est plus celui du niveau demandé.
// On traduit l'écriture KBL en écriture Gemini Lake (séquence i915 : bxt_enable_backlight,
// bxt_set_backlight) et on recalcule le niveau que hwGetCRTC renvoie au système.
// La correction n'est active que si le patch E (hwSetBacklight) a été appliqué ET que les deux
// routes (WriteRegister32, hwGetCRTC) sont posées : sinon les wrappers ne font que repasser
// l'appel à l'original.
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
extern "C" bool PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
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
constexpr size_t kOffMmioLen = 0x1b78;  // uint32_t : taille du MMIO connue du FB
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
bool backlightActive {false};             // vrai seulement si le patch E est en place ET les deux routes posées
uint32_t backlightFreq {kFreqDefault};
bool backlightDiag {false};
volatile SInt32 backlightTraces {0};     // compteur de trace, incrémenté atomiquement

mach_vm_address_t orgWrite32 {0}, orgGetCRTC {0};

using Write32Fn = void (*)(void *that, unsigned long reg, unsigned int val);
using GetCRTCFn = void (*)(void *that, void *fb, void *path);

// Base MMIO de l'IGPU telle que le FB la connaît (this + 0x19f8). Peut être nulle : on ne
// touche alors à aucun registre (et on ne fait que passer l'écriture à l'original).
volatile uint8_t *fbMmio(void *that) {
    if (!that) return nullptr;
    return reinterpret_cast<volatile uint8_t *>(*reinterpret_cast<volatile uint8_t **>(static_cast<uint8_t *>(that) + kOffMmio));
}

// Taille du MMIO connue du FB (this + 0x1b78, uint32_t).
uint32_t fbMmioLen(void *that) {
    if (!that) return 0;
    return *reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(that) + kOffMmioLen);
}

// Le FB lui-même n'écrit un registre que si reg < taille - 4 (désassemblage de WriteRegister32,
// 0x2688b : movl 0x1b78(%rdi),%eax ; addl $-4,%eax ; cmpq %rsi,%rax ; jbe -> on saute l'écriture).
// On exige la même chose pour nos accès aux trois registres BLC (0xC8250..0xC8258) : le plus
// haut est 0xC8258, il faut donc 0xC8258 < taille - 4, sans débordement de « taille - 4 ».
bool fbBlcAccessible(void *that) {
    if (!fbMmio(that)) return false;
    const uint32_t len = fbMmioLen(that);
    if (len <= 4) return false;                  // « len - 4 » ne déborderait pas
    return kBlkDuty1 < len - 4;
}

// Lecture d'un registre BLC dans le MMIO du FB (0 si le MMIO n'est pas connu).
uint32_t fbMmioRead(void *that, unsigned long off) {
    auto mm = fbMmio(that);
    if (!mm) return 0;
    return *reinterpret_cast<volatile uint32_t *>(mm + off);
}

// Une ligne de trace par événement, tant que la limite (50) n'est pas atteinte. Le compteur est
// incrémenté atomiquement : deux appels concurrents ne peuvent pas dépasser la limite.
bool traceSlot() {
    if (!backlightDiag) return false;
    if (OSIncrementAtomic(&backlightTraces) > static_cast<SInt32>(kTraceMax)) return false;
    return true;
}

// WriteRegister32 : on ne touche qu'à 0xC8254 (le format KBL). Tout le reste passe à l'original.
void wWrite32(void *that, unsigned long reg, unsigned int val) {
    // Chemin le plus fréquent : registre quelconque -> appel direct à l'original.
    if (reg != kBlkFreq1) {
        reinterpret_cast<Write32Fn>(orgWrite32)(that, reg, val);
        return;
    }
    // Correction inactive (boot-arg, patch E absent, route absente) ou extinction volontaire
    // (0xC8254 = 0 par DisableDisplay) : on ne touche à rien.
    if (!backlightActive || val == 0) {
        reinterpret_cast<Write32Fn>(orgWrite32)(that, reg, val);
        return;
    }
    // MMIO inaccessible (base nulle ou trop court pour 0xC8258) : l'écriture repart telle quelle.
    if (!fbBlcAccessible(that)) {
        reinterpret_cast<Write32Fn>(orgWrite32)(that, reg, val);
        return;
    }

    const uint32_t maxv = val >> 16;   // maximum KBL
    const uint32_t lvl = val & 0xFFFF;  // niveau KBL
    const uint64_t f = backlightFreq;   // période Gemini Lake
    uint64_t duty = maxv ? static_cast<uint64_t>(lvl) * f / maxv : f;
    if (duty > f) duty = f;             // le cycle ne peut pas dépasser la période

    // i915 (bxt_enable_backlight) : on coupe le PWM (bit 31 de CTL1) avant de changer la période
    // et le cycle, sinon la dalle peut clignoter avec un cycle faux. On garde la valeur lue et on
    // la réécrit à l'identique après : d'autres appelants du FB écrivent 0xC8254 sans jamais
    // rallumer le PWM (hwSetBacklight à 0x3d52a, CamelliaTcon2 à 0x70b97 et 0x72960) — sans cette
    // restitution, le PWM resterait éteint. (Dans le chemin LightUpEDP, le FB écrit 0xC8250 =
    // 0xC0000000 juste après : la restitution est alors sans effet.)
    auto mm = fbMmio(that);
    const uint32_t ctl = *reinterpret_cast<volatile uint32_t *>(mm + kBlkCtl1);
    const bool pwmOn = (ctl & kCtlPwmOn) != 0;
    if (pwmOn)
        reinterpret_cast<Write32Fn>(orgWrite32)(that, kBlkCtl1, ctl & ~kCtlPwmOn);

    // Les écritures passent par l'original (jamais par la route, pour ne pas boucler).
    reinterpret_cast<Write32Fn>(orgWrite32)(that, kBlkFreq1, static_cast<unsigned int>(f));
    reinterpret_cast<Write32Fn>(orgWrite32)(that, kBlkDuty1, static_cast<unsigned int>(duty));

    // PWM rallumé : aucun chemin ne laisse le PWM éteint.
    if (pwmOn)
        reinterpret_cast<Write32Fn>(orgWrite32)(that, kBlkCtl1, ctl);

    if (traceSlot()) {
        SYSLOG("glkfb", "backlight : ecriture KBL 0x%08x (max %u, niveau %u) -> FREQ1 %u, DUTY1 %u, CTL1 %08x",
               static_cast<unsigned>(val), static_cast<unsigned>(maxv), static_cast<unsigned>(lvl),
               static_cast<unsigned>(f), static_cast<unsigned>(duty), static_cast<unsigned>(ctl));
    }
}

// hwGetCRTC : le patch F lit le niveau dans DUTY1 & 0xFFFF, ce qui ne vaut pas pour le format
// KBL (et pas pour une période de 96000, qui dépasse 16 bits). On recalcule le niveau
// (DUTY1 x maximum / FREQ1) et on l'écrit aux deux endroits que le FB lit ensuite.
void wGetCRTC(void *that, void *fb, void *path) {
    reinterpret_cast<GetCRTCFn>(orgGetCRTC)(that, fb, path);
    // Correction inactive : on ne touche à rien (le niveau reste celui du driver).
    if (!backlightActive || !that || !path) return;

    // Mêmes conditions que le code original (0x2ca03..0x2ca29) : chemin eDP (path + 0x28 == 3)
    // et eDP actif (this + 0x1c48 != 0). La condition sur this + 0x2b3c (0x2ca03) est celle du
    // code original : hors de ce cas, il ne touche pas aux niveaux et nous non plus.
    if (*reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(path) + kOffPathType) != 3) return;
    if (*reinterpret_cast<uint8_t *>(static_cast<uint8_t *>(that) + kOffEdp) == 0) return;
    if (*reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(that) + kOffCrtc) == 0) return;

    // MMIO inaccessible : on ne recalcule rien (pas de lecture des registres BLC, pas d'écriture
    // des niveaux).
    if (!fbBlcAccessible(that)) return;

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

    if (traceSlot()) {
        SYSLOG("glkfb", "backlight : hwGetCRTC -> niveau %u (max %u, FREQ1 %u, DUTY1 %u)",
               static_cast<unsigned>(lvl), static_cast<unsigned>(maxv),
               static_cast<unsigned>(f), static_cast<unsigned>(dutyR));
    }
}

// Lecture du boot-arg glkfbpwm dans un tampon. Le noyau peut y écrire le texte (« 96000 ») ou,
// quand la valeur est numérique, le nombre binaire (int) : on traite les deux cas.
// Renvoie la valeur (dans out) et true si elle a pu être lue.
bool parseFreqArg(const char *buf, size_t len, uint32_t &out) {
    if (!buf || len < sizeof(int32_t)) return false;

    if (buf[0] >= '0' && buf[0] <= '9') {
        // Texte : uniquement des chiffres décimaux, 9 au plus (donc pas de débordement).
        uint64_t v = 0;
        size_t digits = 0;
        for (size_t i = 0; i < len && buf[i]; i++) {
            if (buf[i] < '0' || buf[i] > '9') return false;
            if (++digits > 9u) return false;
            v = v * 10 + static_cast<uint64_t>(buf[i] - '0');
        }
        if (digits == 0) return false;
        out = static_cast<uint32_t>(v);      // v <= 999999999 : tient dans uint32_t
        return true;
    }

    // Nombre binaire (int32) écrit par le noyau : les 4 premiers octets du tampon (little-endian).
    const uint32_t raw = static_cast<uint32_t>(static_cast<unsigned char>(buf[0])) |
                         (static_cast<uint32_t>(static_cast<unsigned char>(buf[1])) << 8) |
                         (static_cast<uint32_t>(static_cast<unsigned char>(buf[2])) << 16) |
                         (static_cast<uint32_t>(static_cast<unsigned char>(buf[3])) << 24);
    if (raw > 0x7FFFFFFFu) return false;        // négatif = invalide
    out = raw;
    return true;
}

} // namespace

// Lit les boot-args une fois, au démarrage du plugin.
void glkBacklightInit() {
    static bool done {false};
    if (done) return;
    done = true;

    backlightFreq = kFreqDefault;
    char buf[24] {};
    if (PE_parse_boot_argn("glkfbpwm", buf, static_cast<int>(sizeof(buf)))) {
        uint32_t v {0};
        if (parseFreqArg(buf, sizeof(buf), v)) {
            if (v >= kFreqMin && v <= kFreqMax) {
                backlightFreq = v;
            } else {
                SYSLOG("glkfb", "backlight : glkfbpwm=%u hors limites (%u..%u) -> %u",
                       static_cast<unsigned>(v), static_cast<unsigned>(kFreqMin),
                       static_cast<unsigned>(kFreqMax), static_cast<unsigned>(kFreqDefault));
            }
        } else {
            SYSLOG("glkfb", "backlight : glkfbpwm illisible -> %u", static_cast<unsigned>(kFreqDefault));
        }
    }
    backlightOn = !checkKernelArgument("-glkfbnopwm");
    backlightDiag = checkKernelArgument("-glkfbdiag") && !checkKernelArgument("-glkfbnodiag");
    SYSLOG("glkfb", "backlight : correction PWM %s, FREQ1 %u",
           backlightOn ? "activee" : "desactivee (-glkfbnopwm)", static_cast<unsigned>(backlightFreq));
}

// Route les deux fonctions du FB KBL. patchEOk : le patch E (hwSetBacklight) a-t-il été appliqué ?
// Sans lui, la correction est incohérente (le FB garderait ses écritures KBL) : elle reste inactive.
// À appeler au chargement du FB, après les patches.
void glkBacklightRoute(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size, bool patchEOk) {
    backlightActive = false;

    if (!backlightOn) {
        SYSLOG("glkfb", "backlight : correction desactivee (-glkfbnopwm)");
        return;
    }
    if (!patchEOk) {
        SYSLOG("glkfb", "backlight : patch E (hwSetBacklight) non applique -> correction PWM inactive");
        return;
    }

    KernelPatcher::RouteRequest reqW("__ZN31AppleIntelFramebufferController15WriteRegister32Emj", wWrite32, orgWrite32);
    patcher.clearError();
    const bool okWrite = patcher.routeMultipleLong(index, &reqW, 1, address, size);
    if (okWrite) {
        SYSLOG("glkfb", "backlight : route WriteRegister32 OK");
    } else {
        SYSLOG("glkfb", "backlight : route WriteRegister32 ECHEC (err %d) -> correction PWM inactive",
               static_cast<int>(patcher.getError()));
    }
    patcher.clearError();

    KernelPatcher::RouteRequest reqC("__ZN31AppleIntelFramebufferController9hwGetCRTCEP21AppleIntelFramebufferP21AppleIntelDisplayPath",
                                     wGetCRTC, orgGetCRTC);
    patcher.clearError();
    const bool okGet = patcher.routeMultipleLong(index, &reqC, 1, address, size);
    if (okGet) {
        SYSLOG("glkfb", "backlight : route hwGetCRTC OK");
    } else {
        SYSLOG("glkfb", "backlight : route hwGetCRTC ECHEC (err %d) -> correction PWM inactive",
               static_cast<int>(patcher.getError()));
    }
    patcher.clearError();

    // Les deux routes sont nécessaires : sans la route d'écriture, hwGetCRTC recalculerait un
    // niveau à partir de registres que personne n'a réécrits.
    if (!okWrite || !okGet) {
        SYSLOG("glkfb", "backlight : correction PWM inactive (routes manquantes)");
        return;
    }

    backlightActive = true;
    SYSLOG("glkfb", "backlight : correction PWM active (patch E OK, deux routes posees), FREQ1 %u",
           static_cast<unsigned>(backlightFreq));
}
