// GLKFBPatch : applique les patches A-G (i915 -> GLK) à AppleIntelKBLGraphicsFramebuffer
// 10.14.0 (12.0.0) quand kextd le charge. Remplace l'essai fb2 (Kernel > Patch OC),
// inutilisable car ce kext n'est pas dans le prelinkedkernel.
// 2.3.3 : le noyau voit le chemin résolu (Resources est un lien vers Versions/Current/Resources) : Versions/A.
// 2.3.2 : chemin réel de WindowServer sous Mojave : SkyLight.framework/Resources (2.3.1 visait CoreGraphics, absent).
// 2.3.1 : les pilotes KBL Metal/GL sont dans le cache dyld partagé : Lilu n'applique les patchs du cache qu'aux processus
//       listés (ProcInfo), au lancement. Sans liste, seule 1 réécriture native sur 45 (MTL) arrivait dans WindowServer.
//       Liste : WindowServer + /Applications/*.
// 2.3 : 14 réécritures natives de plus dans WindowServer (pilote Metal, dont la boucle 0x11833 = ~24 % des traps) et 2 dans le
//       pilote GL ; détecteur AVX/AVX-512/BMI1 : journal + fenêtre une fois par appli (-glkfbnoavxalert : journal seul).
// 2.2.1 : batman=0 dans la config (journal de debug de la batterie) ; sysctl debug.glkfb_bmi2 (stats BMI2 sans diagnostic).
// 2.2 : sites BMI2 chauds en code natif (native_patches.hpp, -glkfbnonative pour les enlever) ; diagnostics opt-in (-glkfbdiag) :
//       les routes correctives restent posées, mais plus de trace, de minuterie ni de fichiers /var/log/glkfb-* par défaut.
// 2.1.2 : snoop PPAT GLK par défaut (cause des boots noirs), actif même avec -glkfbnodiag ; -glkfbnosnoop pour l'enlever.
// 2.1.1 : trace « entrees WB sans snoop » dans initCache (cause des boots noirs fb26).
// 2.1 : -glkfbgl : même correctif de famille dans le pilote OpenGL (USC::CreateCompiler).
// 2.0 : -glkfbigc : le compilateur de shaders (IGC) reçoit la famille GLK au lieu de KBL (émulation 64 bits, code GEN9 LP).
// 1.5 : émulation BMI2 des processus (bmi2hook.cpp) : les pilotes Metal/GL KBL en contiennent, le N4120 non.
// 1.6 : trace de la topologie GT vue par l'accélérateur (getGPUInfo), fichiers diag nommés par boot.
// 1.5.2 : neutralise les statistiques KBL qui divisent par zéro sur GLK quand WindowServer les lit.
// 1.4 : trace des fonctions d'alimentation du FB (glkDiagRoute).
// 1.2 : diagnostic matériel différé (glkdiag.cpp), fichiers /var/log/glkfb-*.
// 002 : correction du PWM de la lumière de fond (backlight.cpp) : l'écriture KBL du FB (0xC8254)
//       est traduite en écriture Gemini Lake (FREQ1/DUTY1), et le niveau lu est recalculé.
//       La correction n'est active que si le patch E (hwSetBacklight) a été appliqué et que les
//       deux routes (WriteRegister32, hwGetCRTC) sont posées.
#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>
#include <Headers/kern_user.hpp>
#include "patches.hpp"
#include "glkdiag.hpp"
#include "bmi2hook.hpp"
#include "backlight.hpp"

static const char *kblPath[] {
    "/System/Library/Extensions/AppleIntelKBLGraphicsFramebuffer.kext/Contents/MacOS/AppleIntelKBLGraphicsFramebuffer"
};
static const char *accPath[] {
    "/System/Library/Extensions/AppleIntelKBLGraphics.kext/Contents/MacOS/AppleIntelKBLGraphics"
};
static KernelPatcher::KextInfo glkKexts[] {
    {"com.apple.driver.AppleIntelKBLGraphicsFramebuffer", kblPath, arrsize(kblPath), {true}, {}, KernelPatcher::KextInfo::Unloaded},
    {"com.apple.driver.AppleIntelKBLGraphics", accPath, arrsize(accPath), {true}, {}, KernelPatcher::KextInfo::Unloaded},
};
static KernelPatcher::KextInfo &kblKext = glkKexts[0];
static KernelPatcher::KextInfo &accKext = glkKexts[1];
static bool allowAccel = false;

// fb3 : le Metal KBL (AppleIntelKBLGraphicsMTLDriver) fait planter WindowServer (SIGILL) sur GLK.
// On empêche IntelAccelerator de s'attacher : WindowServer tourne alors sans accélération.
static IOService *accProbeNo(IOService *, IOService *, SInt32 *) {
    SYSLOG("glkfb", "IntelAccelerator::probe refuse (accel KBL bloque)");
    return nullptr;
}

static void blockAccel(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
    KernelPatcher::RouteRequest req("__ZN16IntelAccelerator5probeEP9IOServicePi", accProbeNo);
    if (patcher.routeMultipleLong(index, &req, 1, address, size))
        SYSLOG("glkfb", "accel KBL : probe redirige");
    else
        SYSLOG("glkfb", "accel KBL : ECHEC redirection probe (err %d)", static_cast<int>(patcher.getError()));
    patcher.clearError();
}

// Le pilote KBL attache l'accélérateur sur GLK, mais ses statistiques de performance n'initialisent
// pas leur diviseur. WindowServer lit ces statistiques au démarrage et provoque une panique #DE.
// Elles ne participent ni au rendu ni au scheduling : on les désactive uniquement avec -glkfbaccel.
static void disablePerformanceStats(void *, OSDictionary *, bool) {
    static bool reported = false;
    if (!reported) { SYSLOG("glkfb", "stats KBL desactivees (diviseur GLK nul)"); reported = true; }
}

static void patchAccel(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
    KernelPatcher::RouteRequest req("__ZN17IGAccelStatistics21writePerformanceStatsEP12OSDictionaryb", disablePerformanceStats);
    if (patcher.routeMultipleLong(index, &req, 1, address, size))
        SYSLOG("glkfb", "stats KBL : writePerformanceStats redirige");
    else
        SYSLOG("glkfb", "stats KBL : ECHEC redirection (err %d)", static_cast<int>(patcher.getError()));
    patcher.clearError();
}

// 2.0.4 : -glkfbrpcs. Chaque contexte GPU reçoit R_PWR_CLK_STATE (0x20C8, image de contexte RCS, IGHardwareContext::initWithOptions
// 0x1e280) = 0x80000000 | (accel+0xda8 << 4) | accel+0xdac, avec +0xda8 = 8 (EU max) et +0xdac = 2 (EU min) posés en dur dans
// IntelAccelerator::start (0x28289). Aucun champ subslice. GLK peut éteindre un subslice entier (i915 : has_subslice_pg pour GEN9 LP
// avec > 1 subslice) ; i915 demande donc SS_CNT_ENABLE (bit 11) | 2 subslices (bits 10:8) et EU min = max = 8 -> 0x80000A88.
// Les rapports de blocage montraient le subslice 1 lisant 0 partout. Deux patches du kext accel (motifs uniques) :
//   (a) movabs $0x200000008 -> $0x800000008 (EU min 2 -> 8) ; (b) lea -0x80000000(%rax,%rcx) -> base 0x80000A00.
static const uint8_t rpcsFindA[] {0x48,0xba,0x08,0,0,0,0x02,0,0,0, 0x48,0x89,0x93,0xa8,0x0d,0,0};
static const uint8_t rpcsReplA[] {0x48,0xba,0x08,0,0,0,0x08,0,0,0, 0x48,0x89,0x93,0xa8,0x0d,0,0};
static const uint8_t rpcsFindB[] {0x8d,0x84,0x08,0x00,0x00,0x00,0x80};
static const uint8_t rpcsReplB[] {0x8d,0x84,0x08,0x00,0x0a,0x00,0x80};
// 2.0.5 : fb24 (les deux patches, RPCS 0x80000A88) -> chaque contexte GPU bloque au démarrage (IPEHR 0, Ring_Enable/GAM), mais le
// subslice 1 lit enfin des valeurs réelles (alimenté). Patches séparés : -glkfbrpcs = seulement (b), subslices -> 0x80000A82 ;
// -glkfbrpcseu = aussi (a), EU min 8 (cassait les contextes en fb24).
static void patchRpcs(KernelPatcher &patcher, bool euMin) {
    const struct { const char *name; const uint8_t *f, *r; size_t n; bool on; } ps[] {
        {"RPCS EU min 2->8", rpcsFindA, rpcsReplA, sizeof(rpcsFindA), euMin},
        {"RPCS base 0x80000000->0x80000A00 (2 subslices)", rpcsFindB, rpcsReplB, sizeof(rpcsFindB), true},
    };
    for (auto &p : ps) {
        if (!p.on) { SYSLOG("glkfb", "%s : non demande", p.name); continue; }
        KernelPatcher::LookupPatch lp {&accKext, p.f, p.r, p.n, 1};
        patcher.clearError();
        patcher.applyLookupPatch(&lp);
        SYSLOG("glkfb", "%s : %s (err %d)", p.name, patcher.getError() == KernelPatcher::Error::NoError ? "OK" : "ECHEC",
               static_cast<int>(patcher.getError()));
        patcher.clearError();
    }
}

static void onKextLoad(void *, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
    if (index == accKext.loadIndex) {
        if (!allowAccel) blockAccel(patcher, index, address, size);
        else {
            patchAccel(patcher, index, address, size);
            if (checkKernelArgument("-glkfbrpcs")) patchRpcs(patcher, checkKernelArgument("-glkfbrpcseu"));
            glkDiagRouteAccel(patcher, index, address, size);
        }
        return;
    }
    if (index != kblKext.loadIndex) return;
    unsigned ok = 0;
    // 002 : le patch E (hwSetBacklight) est celui qui écrit le DUTY1 à la manière Gemini Lake :
    // la correction du PWM ne vaut que s'il a été appliqué.
    bool patchEOk = false;
    for (auto &p : glkPatches) {
        KernelPatcher::LookupPatch lp {&kblKext, p.find, p.repl, p.size, 1};
        patcher.clearError();
        patcher.applyLookupPatch(&lp);
        auto err = patcher.getError();
        if (err == KernelPatcher::Error::NoError) {
            ok++;
            SYSLOG("glkfb", "patch %s OK", p.name);
            if (p.name[0] == 'E' && p.name[1] == ' ') patchEOk = true;
        } else {
            SYSLOG("glkfb", "patch %s ECHEC (err %d)", p.name, static_cast<int>(err));
        }
        patcher.clearError();
    }
    SYSLOG("glkfb", "%u/%lu patches appliques", ok, arrsize(glkPatches));
    glkDiagStart();
    glkDiagRoute(patcher, index, address, size);
    // 002 : correction du PWM de la lumière de fond (routes WriteRegister32 et hwGetCRTC).
    glkBacklightRoute(patcher, index, address, size, patchEOk);
}

// 2.0 : -glkfbigc. Le pilote Metal KBL décrit la cible à son compilateur de shaders (IGC, libigc.dylib) avec une
// structure PLATFORM d'Intel copiée d'une constante (__TEXT,__const, fichier 0xc19d0, motif unique) :
// eProductFamily 19 (IGFX_KABYLAKE), PCH 5, cœurs affichage/rendu 12 (GEN9), puis 1, 15. IGC n'active son émulation des entiers
// 64 bits (Emu64Ops, absents du matériel GEN9 LP) que pour les familles {22,23,24,29-32,34}, et ne choisit la génération de code
// vISA BXT (GEN9 LP) que pour 22 ou 23 (23 = IGFX_GEMINILAKE). On remplace 19 par 23 dans les pages du pilote Metal
// (UserPatcher de Lilu : patch des pages validées du fichier, dans tous les processus qui chargent le pilote).
// Le pilote GL n'a pas ce motif : voir glPatches (2.1).
int glkIgcStatus {-1};  // -1 : non demandé ; sinon code LiluAPI::Error d'onProcLoad (0 = enregistré)
static const uint8_t igcFind[] {0x13,0,0,0, 0x05,0,0,0, 0x0c,0,0,0, 0x0c,0,0,0, 0x01,0,0,0, 0x0f,0,0,0};
static const uint8_t igcRepl[] {0x17,0,0,0, 0x05,0,0,0, 0x0c,0,0,0, 0x0c,0,0,0, 0x01,0,0,0, 0x0f,0,0,0};
static_assert(sizeof(igcFind) == sizeof(igcRepl), "taille du patch IGC");
static UserPatcher::BinaryModPatch igcPatches[] {
    // section 1 : une section 0 (SectionDisabled) n'est jamais appliquée par Lilu
    {CPU_TYPE_X86_64, 0, igcFind, igcRepl, sizeof(igcFind), 0, 1, UserPatcher::FileSegment::SegmentTextConst, 1},
};
// 2.0.1 : fb19 -> MTLCompilerService abort « Unsupported platform » dans LinkGPUEncoderModule (libMTLIGCCompilerPlugin.dylib,
// 0xc47). Cette fonction choisit la bibliothèque bitcode ICB du pilote par une table de sauts indexée par famille - 13
// (__TEXT,__text 0xdd4, 21 entrées, motif unique) : 19/20 -> pilote KBL (0xc96), 23 -> assert (0xd6a). On fait pointer l'entrée 23
// (index 10) vers le cas KBL : déplacement 0xffffff96 -> 0xfffffec2.
static const uint8_t plugFind[] {
    0x71,0xff,0xff,0xff, 0x71,0xff,0xff,0xff, 0x96,0xff,0xff,0xff, 0x71,0xff,0xff,0xff, 0x96,0xff,0xff,0xff, 0xe4,0xfe,0xff,0xff,
    0xc2,0xfe,0xff,0xff, 0xc2,0xfe,0xff,0xff, 0x96,0xff,0xff,0xff, 0x96,0xff,0xff,0xff, 0x96,0xff,0xff,0xff, 0x96,0xff,0xff,0xff,
    0x96,0xff,0xff,0xff, 0xdd,0xfe,0xff,0xff, 0x96,0xff,0xff,0xff, 0xcb,0xfe,0xff,0xff, 0xcb,0xfe,0xff,0xff, 0x96,0xff,0xff,0xff,
    0x96,0xff,0xff,0xff, 0xd4,0xfe,0xff,0xff, 0xd4,0xfe,0xff,0xff,
};
static const uint8_t plugRepl[] {
    0x71,0xff,0xff,0xff, 0x71,0xff,0xff,0xff, 0x96,0xff,0xff,0xff, 0x71,0xff,0xff,0xff, 0x96,0xff,0xff,0xff, 0xe4,0xfe,0xff,0xff,
    0xc2,0xfe,0xff,0xff, 0xc2,0xfe,0xff,0xff, 0x96,0xff,0xff,0xff, 0x96,0xff,0xff,0xff, 0xc2,0xfe,0xff,0xff, 0x96,0xff,0xff,0xff,
    0x96,0xff,0xff,0xff, 0xdd,0xfe,0xff,0xff, 0x96,0xff,0xff,0xff, 0xcb,0xfe,0xff,0xff, 0xcb,0xfe,0xff,0xff, 0x96,0xff,0xff,0xff,
    0x96,0xff,0xff,0xff, 0xd4,0xfe,0xff,0xff, 0xd4,0xfe,0xff,0xff,
};
static_assert(sizeof(plugFind) == 84 && sizeof(plugFind) == sizeof(plugRepl), "taille du patch de table du plugin");
static UserPatcher::BinaryModPatch plugPatches[] {
    {CPU_TYPE_X86_64, 0, plugFind, plugRepl, sizeof(plugFind), 0, 1, UserPatcher::FileSegment::SegmentTextText, 1},
};
// 2.1.1 : trace « entrees WB sans snoop » dans initCache (cause des boots noirs fb26).
// 2.1 : -glkfbgl (avec -glkfbigc). Le pilote GL KBL embarque son propre IGC et ne lit pas de constante : USC::CreateCompiler
// (usc_interface.cpp, tranche x86_64, vmaddr 0x20b779, fichier 0x20c779, motif unique dans la tranche) remplit PLATFORM_STR
// selon le device-id PCI. Le device-id usurpé du Y13, 0x87c0 (KBL-Y), tombe dans le cas KBL commun :
// mov $0xc,%eax (cœur GEN9) ; mov $5,%ecx ; mov $0x13,%esi (famille KBL) ; mov $0x80,%edx. On remplace 0x13 par 0x17 (GLK).
// Ce cas sert aussi d'autres device-id KBL/CFL, sans importance : le plugin ne tourne que sur le Y13.
static const uint8_t glFind[] {0xb8,0x0c,0,0,0, 0xb9,0x05,0,0,0, 0xbe,0x13,0,0,0, 0xba,0x80,0,0,0};
static const uint8_t glRepl[] {0xb8,0x0c,0,0,0, 0xb9,0x05,0,0,0, 0xbe,0x17,0,0,0, 0xba,0x80,0,0,0};
static_assert(sizeof(glFind) == sizeof(glRepl), "taille du patch GL");
static UserPatcher::BinaryModPatch glPatches[] {
    {CPU_TYPE_X86_64, 0, glFind, glRepl, sizeof(glFind), 0, 1, UserPatcher::FileSegment::SegmentTextText, 1},
};
// 2.2 : sites BMI2 chauds réécrits en code natif (native/gen_native.py, vérifiés sous Rosetta) : moins de #UD émulés.
// Appliqués dès que l'accélération est autorisée, indépendamment de -glkfbigc / -glkfbgl ; -glkfbnonative pour les enlever.
#include "native_patches.hpp"
static const char mtlPath[] {"/System/Library/Extensions/AppleIntelKBLGraphicsMTLDriver.bundle/Contents/MacOS/AppleIntelKBLGraphicsMTLDriver"};
static const char plugPath[] {"/System/Library/Extensions/AppleIntelGraphicsShared.bundle/Contents/MacOS/libMTLIGCCompilerPlugin.dylib"};
static const char glPath[] {"/System/Library/Extensions/AppleIntelKBLGraphicsGLDriver.bundle/Contents/MacOS/AppleIntelKBLGraphicsGLDriver"};
static UserPatcher::BinaryModPatch mtlAll[arrsize(igcPatches) + arrsize(nativeMTLPatches)];
static UserPatcher::BinaryModPatch glAll[arrsize(glPatches) + arrsize(nativeGLPatches)];
static UserPatcher::BinaryModInfo userMods[3] {};
// 2.3.1 : processus qui reçoivent les patchs du cache dyld (copie privée des pages patchées, ~55 pages au plus par processus).
static const char wsPath[] {"/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer"};
static const char appsPrefix[] {"/Applications/"};
static UserPatcher::ProcInfo userProcs[] {
    {wsPath, sizeof(wsPath) - 1, 1, UserPatcher::ProcInfo::MatchExact},
    {appsPrefix, sizeof(appsPrefix) - 1, 1, UserPatcher::ProcInfo::MatchPrefix},
};
static void userProcLoaded(void *, UserPatcher &, vm_map_t, const char *, size_t) {}

template <size_t N>
static size_t appendPatches(UserPatcher::BinaryModPatch *dst, size_t at, const UserPatcher::BinaryModPatch (&src)[N]) {
    for (size_t i = 0; i < N; i++) dst[at + i] = src[i];
    return at + N;
}

static void pluginStart() {
    allowAccel = checkKernelArgument("-glkfbaccel");
    SYSLOG("glkfb", "start (accel KBL %s)", allowAccel ? "autorise" : "bloque");
    // 002 : boot-args du PWM de la lumière de fond (glkfbpwm, -glkfbnopwm).
    glkBacklightInit();
    // Jamais la variante Force d'onProcLoad (elle panique en cas d'échec) : on note le code et on continue sans le patch.
    bool igc = allowAccel && checkKernelArgument("-glkfbigc");
    bool gl = igc && checkKernelArgument("-glkfbgl");
    bool native = allowAccel && !checkKernelArgument("-glkfbnonative");
    size_t nm = 0, nmtl = 0, ngl = 0;
    if (igc) nmtl = appendPatches(mtlAll, nmtl, igcPatches);
    if (native) nmtl = appendPatches(mtlAll, nmtl, nativeMTLPatches);
    if (gl) ngl = appendPatches(glAll, ngl, glPatches);
    if (native) ngl = appendPatches(glAll, ngl, nativeGLPatches);
    if (nmtl) userMods[nm++] = {mtlPath, mtlAll, nmtl, 0, 0, 0, 0};
    if (igc) userMods[nm++] = {plugPath, plugPatches, arrsize(plugPatches), 0, 0, 0, 0};
    if (ngl) userMods[nm++] = {glPath, glAll, ngl, 0, 0, 0, 0};
    if (nm) {
        int st = static_cast<int>(lilu.onProcLoad(userProcs, arrsize(userProcs), userProcLoaded, nullptr, userMods, nm));
        if (igc) glkIgcStatus = st;
        SYSLOG("glkfb", "patchs utilisateur : IGC %s, GL %s, natif BMI2 %s (MTL %lu, GL %lu), onProcLoad -> %d",
               igc ? "oui" : "non", gl ? "oui" : "non", native ? "oui" : "non",
               native ? arrsize(nativeMTLPatches) : 0UL, native ? arrsize(nativeGLPatches) : 0UL, st);
    }
    lilu.onPatcherLoadForce([](void *, KernelPatcher &patcher) { bmi2HookInstall(patcher); });
    lilu.onKextLoadForce(glkKexts, arrsize(glkKexts), onKextLoad);
}

static const char *bootargOff[] {"-glkfboff"};
static const char *bootargDebug[] {"-glkfbdbg"};
static const char *bootargBeta[] {"-glkfbbeta"};

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery | LiluAPI::AllowSafeMode,
    bootargOff, arrsize(bootargOff),
    bootargDebug, arrsize(bootargDebug),
    bootargBeta, arrsize(bootargBeta),
    KernelVersion::Mojave, KernelVersion::Mojave,
    pluginStart
};
