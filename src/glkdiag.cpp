// glkdiag : diagnostic « à l'aveugle » de l'affichage GLK sous le framebuffer KBL.
// Lancé au chargement d'AppleIntelKBLGraphicsFramebuffer. À des instants fixes après ce chargement,
// il lit l'état matériel et l'écrit dans des fichiers /var/log/glkfb-*.txt (et un résumé dans le log système) :
//   - config PCI de l'IGPU (ids, BAR, GGC/BDSM = mémoire volée)
//   - registres nommés : plan primaire/curseur/scaler du pipe A, timings et DDI des transcodeurs A et EDP,
//     DDI A / DP_TP, power wells, CDCLK/DE PLL, PLL de port, panneau (PP_*), rétroéclairage (BXT_BLC_*),
//     interruptions DE (underrun...), DBUF, compteur de trames et ligne de balayage (pipe vivant ou non)
//   - blocs bruts (hexdump) des zones affichage
//   - entrées GGTT autour de PLANE_SURF (adresse physique réelle lue par le balayage)
//   - capture brute de la surface balayée via l'ouverture GMADR (BAR2), à détuiler côté Mac
//   - IORegistry sérialisé de l'IGPU et de ses enfants (framebuffers, écrans)
//   - 1.3 : registres de fence (0x100000..), 2e capture lue directement en mémoire physique (contourne les fences),
//     comparaison aperture/physique = présence d'un détuilage CPU
//   - 1.3 : -glkfblinear : si la mémoire est linéaire (captures identiques), passe le plan 1A en linéaire
//     (tiling 0, stride = pitch/64) et le maintient (revérifié chaque seconde, car un modeset le remet)
//   - 1.4 : trace horodatée (glkfb-trace.txt) des appels clientNotify / setPowerWellState / initDisplayEngine /
//     uninitDisplayEngine du FB KBL, avec DBUF_CTL, PWR_WELL_CTL2 et DDI_BUF_CTL_A avant et après chaque appel
//   - 1.4 : -glkfbdbuf : remet DBUF_CTL bit 31 (power request) dès qu'il retombe et trace si bit 30 (state) suit
//   - 1.4 : blocs PHY1 (0x162000..0x163000 : port A eDP sur GLK) et PHY0 dans les dumps bruts
//   - 1.7 : correctif DBUF dans uninitDisplayEngine (-glkfbnodbuffix), topologie GT1 + fréquences GLK (-glkfbnotopo)
//   - 1.8 : trace du _WA_TABLE / table SKU ; -glkfbwa64 (WA GLK 64 bits), -glkfbwaa64 (A64)
//   - 2.0.6 : -glkfbnohash : bits WA 1042/1043 (hash « LLC » du PBE/échantillonneur/affichage) effacés
//   - 2.0.5 : -glkfbrpcs = subslices seulement (0x80000A82), -glkfbrpcseu = EU min 8 en plus
//   - 2.0.4 : -glkfbrpcs (GLKFBPatch.cpp) : R_PWR_CLK_STATE = 0x80000A88 comme i915 GLK ; EU max/min et 0x20C8 tracés après start
//   - 2.1.2 : snoop par défaut, -glkfbnosnoop pour l'enlever (-glkfbsnoop n'a plus d'effet).
//   - 2.0.3 : -glkfbsnoop : bit snoop GLK (6) sur les entrées PPAT WB après IGMemoryManager::initCache ; PPAT tracé
//   - 2.0.2 : -glkfbnorc (compression de rendu désactivée), bits 18/19 de +0x1018 tracés après start
//   - 2.0 : -glkfbigc (GLKFBPatch.cpp) : famille IGC KBL 19 -> GLK 23 dans le pilote Metal (UserPatcher), statut trace ici
//   - 1.9 : trace de get_hw_caps (hwCaps vus par Metal/GL) ; -glkfbeu10 (7 threads/EU KBL -> borne GLK), -glkfbcaps3d
//   - 1.7.2 : routes longues (compatibles WhateverGreen, panique fb15) ; -glkfbpreemptcmd = préemption au niveau commande
//   - 1.7.1 : fréquences GLK en 50/3 MHz ; préemption désactivée (Development/EnablePreemption=0, -glkfbpreempt pour la garder)
//   - 1.7 : -glkfbcycle : défilement en direct des variantes du plan 1A (tiling / ordre RGB), voir cycleTick
//   - 001 : PSR (auto-refresh) du transcodeur EDP, table de gama du pipe A, échantillon de 64 pixels de la
//     surface affichée ; despejo à la demande par la sysctl debug.glkfb.dump (écriture : root seulement)
//   - 001 (R1) : sysctl debug.glkfb.dump sous le noeud debug.glkfb ; occupation par OSCompareAndSwap ;
//     lecture distinguée par req->newptr ; despejo manuel et étapes automatiques sérialisés par un IOLock ;
//     PLANE_OFFSET_1_A appliqué à l'échantillon ; géométrie X-tiled corrigée (tuiles de 4 Ko sur 8 lignes)
//   - 001 (R2) : IOLock de sérialisation alloué une seule fois ; s'il est impossible à allouer, le despejo
//     manuel (sysctl) et les sections PSR/GAMA/AMOSTRA des étapes automatiques ne sont pas activés ;
//     ensureMmio() prend le verrou lui-même (ensureMmioLocked() pour tick/dumpTick qui l'ont déjà pris) ;
//     échantillon : colonne hors pitch (px * 4 >= pitch) et ligne hors des lignes de la géométrie
//     (py = oy + y) = pixel illisible
// Boot-args : -glkfbnodiag (aucun diag), -glkfbnoshot (pas de capture), -glkfblinear, -glkfbdbuf (expériences).

#include <Headers/kern_api.hpp>
#include <Headers/kern_file.hpp>
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <kern/thread_call.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include "glkdiag.hpp"
#include "bmi2hook.hpp"

// USER_ADDR_NULL : normalement fourni par le SDK (mach/vm_types.h). On le définit au cas où le SDK
// utilisé ne l'aurait pas : c'est la seule façon de distinguer une lecture d'une écriture (req->newptr).
#ifndef USER_ADDR_NULL
#define USER_ADDR_NULL ((user_addr_t)0)
#endif

namespace {

// --------- tampon texte ---------
struct Text {
    char *buf {nullptr};
    size_t cap {0}, len {0};
    bool init(size_t c) { buf = static_cast<char *>(IOMalloc(c)); cap = buf ? c : 0; len = 0; if (buf) buf[0] = 0; return buf; }
    void free() { if (buf) IOFree(buf, cap); buf = nullptr; cap = len = 0; }
    void add(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (!buf || len + 1 >= cap) return;
        va_list va; va_start(va, fmt);
        int n = vsnprintf(buf + len, cap - len, fmt, va);
        va_end(va);
        if (n > 0) len = (len + n < cap) ? len + n : cap - 1;
    }
    void raw(const char *s, size_t n) {
        if (!buf) return;
        if (len + n + 1 > cap) n = cap - len - 1;
        memcpy(buf + len, s, n); len += n; buf[len] = 0;
    }
};

// --------- registres ---------
struct Reg { const char *name; uint32_t off; };

// Registres « légers », relus à chaque échantillon (pour voir ce qui bouge).
const Reg lightRegs[] {
    {"PIPEDSL_A (ligne balayee)", 0x70000},
    {"PIPE_FRMCOUNT_A",           0x70040},
    {"PIPECONF_A",                0x70008},
    {"PIPECONF_EDP",              0x7F008},
    {"PLANE_CTL_1_A",             0x70180},
    {"PLANE_SURF_1_A",            0x7019C},
    {"PLANE_SURFLIVE_1_A",        0x701AC},
    {"PLANE_STRIDE_1_A",          0x70188},
    {"PLANE_SIZE_1_A",            0x70190},
    {"DDI_BUF_CTL_A",             0x64000},
    {"DP_TP_STATUS_A",            0x64044},
    {"PP_STATUS",                 0xC7200},
    {"PP_CONTROL",                0xC7204},
    {"BXT_BLC_PWM_CTL1",          0xC8250},
    {"BXT_BLC_PWM_FREQ1",         0xC8254},
    {"BXT_BLC_PWM_DUTY1",         0xC8258},
    {"DE_PIPE_ISR_A",             0x44400},
    {"DE_PIPE_IIR_A",             0x44408},
    {"DE_PORT_ISR",               0x44440},
    {"DE_MISC_ISR",               0x44460},
    {"PWR_WELL_CTL2",             0x45404},
    {"FUSE_STATUS",               0x42000},
};

// Registres complets, nommés (lus aux instants « full »).
const Reg fullRegs[] {
    // Plan primaire pipe A (SKL+)
    {"PLANE_CTL_1_A", 0x70180}, {"PLANE_STRIDE_1_A", 0x70188}, {"PLANE_POS_1_A", 0x7018C},
    {"PLANE_SIZE_1_A", 0x70190}, {"PLANE_KEYVAL_1_A", 0x70194}, {"PLANE_KEYMSK_1_A", 0x70198},
    {"PLANE_SURF_1_A", 0x7019C}, {"PLANE_KEYMAX_1_A", 0x701A0}, {"PLANE_OFFSET_1_A", 0x701A4},
    {"PLANE_SURFLIVE_1_A", 0x701AC}, {"PLANE_AUX_DIST_1_A", 0x701C0}, {"PLANE_AUX_OFFSET_1_A", 0x701C4},
    {"PLANE_COLOR_CTL_1_A (GLK)", 0x701CC}, {"PLANE_BUF_CFG_1_A", 0x7027C},
    {"PLANE_WM_1_A_0", 0x70240}, {"PLANE_WM_1_A_1", 0x70244}, {"PLANE_WM_1_A_7", 0x7025C}, {"PLANE_WM_TRANS_1_A", 0x70268},
    {"PLANE_CTL_2_A", 0x70280}, {"PLANE_SURF_2_A", 0x7029C},
    {"CURCNTR_A", 0x70080}, {"CURBASE_A", 0x70084},
    // Pipe A
    {"PIPEDSL_A", 0x70000}, {"PIPECONF_A", 0x70008}, {"PIPE_FRMCOUNT_A", 0x70040},
    {"PIPESRC_A", 0x6001C}, {"PIPE_MISC_A", 0x70030}, {"GAMMA_MODE_A", 0x4A480}, {"CSC_MODE_A", 0x49028},
    // Scaler / panel fitter pipe A
    {"PS_CTRL_1_A", 0x68180}, {"PS_WIN_POS_1_A", 0x68170}, {"PS_WIN_SZ_1_A", 0x68174},
    {"PS_CTRL_2_A", 0x68280}, {"PS_WIN_POS_2_A", 0x68270}, {"PS_WIN_SZ_2_A", 0x68274},
    // Transcodeur A
    {"HTOTAL_A", 0x60000}, {"HBLANK_A", 0x60004}, {"HSYNC_A", 0x60008},
    {"VTOTAL_A", 0x6000C}, {"VBLANK_A", 0x60010}, {"VSYNC_A", 0x60014},
    {"DATA_M1_A", 0x60030}, {"DATA_N1_A", 0x60034}, {"LINK_M1_A", 0x60040}, {"LINK_N1_A", 0x60044},
    {"TRANS_DDI_FUNC_CTL_A", 0x60400}, {"TRANS_MSA_MISC_A", 0x60410}, {"TRANS_CLK_SEL_A", 0x46140},
    // Transcodeur EDP
    {"HTOTAL_EDP", 0x6F000}, {"HBLANK_EDP", 0x6F004}, {"HSYNC_EDP", 0x6F008},
    {"VTOTAL_EDP", 0x6F00C}, {"VBLANK_EDP", 0x6F010}, {"VSYNC_EDP", 0x6F014},
    {"PIPESRC_EDP?", 0x6F01C},
    {"DATA_M1_EDP", 0x6F030}, {"DATA_N1_EDP", 0x6F034}, {"LINK_M1_EDP", 0x6F040}, {"LINK_N1_EDP", 0x6F044},
    {"TRANS_DDI_FUNC_CTL_EDP", 0x6F400}, {"TRANS_MSA_MISC_EDP", 0x6F410}, {"PIPECONF_EDP", 0x7F008},
    // DDI / DP
    {"DDI_BUF_CTL_A", 0x64000}, {"DDI_BUF_CTL_B", 0x64100}, {"DDI_BUF_CTL_C", 0x64200},
    {"DP_TP_CTL_A", 0x64040}, {"DP_TP_STATUS_A", 0x64044}, {"DP_AUX_CH_CTL_A", 0x64010},
    // PLL de port BXT/GLK + PHY
    {"BXT_PORT_PLL_ENABLE_A", 0x46074}, {"BXT_PORT_PLL_ENABLE_B", 0x46078}, {"BXT_PORT_PLL_ENABLE_C", 0x4607C},
    {"BXT_P_CR_GT_DISP_PWRON", 0x138090}, {"BXT_PHY_CTL_A", 0x64C00}, {"BXT_PHY_CTL_B", 0x64C10},
    {"BXT_PORT_CL1CM_DW0_BC (PHY0)", 0x6C000}, {"BXT_PORT_CL1CM_DW0_A (PHY1)", 0x162000},
    // Power wells / horloges
    {"PWR_WELL_CTL1 (BIOS)", 0x45400}, {"PWR_WELL_CTL2 (driver)", 0x45404}, {"PWR_WELL_CTL3", 0x45408},
    {"PWR_WELL_CTL4 (debug)", 0x4540C}, {"PWR_WELL_CTL_AUX2", 0x45444}, {"FUSE_STATUS", 0x42000},
    {"CDCLK_CTL", 0x46000}, {"BXT_DE_PLL_CTL", 0x6D000}, {"BXT_DE_PLL_ENABLE", 0x46070},
    {"DBUF_CTL", 0x45008}, {"WM_LINETIME_A", 0x45270}, {"DC_STATE_EN", 0x45504}, {"DC_STATE_DEBUG", 0x45520},
    {"CHICKEN_PAR1_1", 0x42080}, {"GEN8_CHICKEN_DCPR_1", 0x46430}, {"NDE_RSTWRN_OPT", 0x46408},
    // Panneau / rétroéclairage
    {"PP_STATUS", 0xC7200}, {"PP_CONTROL", 0xC7204}, {"PP_ON_DELAYS", 0xC7208}, {"PP_OFF_DELAYS", 0xC720C},
    {"BXT_BLC_PWM_CTL1", 0xC8250}, {"BXT_BLC_PWM_FREQ1", 0xC8254}, {"BXT_BLC_PWM_DUTY1", 0xC8258},
    {"BXT_BLC_PWM_CTL2", 0xC8350}, {"BXT_BLC_PWM_FREQ2", 0xC8354}, {"BXT_BLC_PWM_DUTY2", 0xC8358},
    {"BLC_PWM_CPU_CTL2 (KBL)", 0x48250}, {"BLC_PWM_CPU_CTL (KBL)", 0x48254}, {"BLC_PWM_PCH_CTL1 (KBL)", 0xC8250},
    // Interruptions
    {"GEN8_MASTER_IRQ", 0x44200}, {"DE_PIPE_ISR_A", 0x44400}, {"DE_PIPE_IMR_A", 0x44404}, {"DE_PIPE_IIR_A", 0x44408},
    {"DE_PIPE_IER_A", 0x4440C}, {"DE_PORT_ISR", 0x44440}, {"DE_PORT_IIR", 0x44448},
    {"DE_MISC_ISR", 0x44460}, {"DE_MISC_IIR", 0x44468},
    // Fences (détuilage CPU par l'aperture) : 32 x 64 bits
    {"FENCE0_LO", 0x100000}, {"FENCE0_HI", 0x100004}, {"FENCE1_LO", 0x100008}, {"FENCE1_HI", 0x10000C},
    {"FENCE2_LO", 0x100010}, {"FENCE2_HI", 0x100014}, {"FENCE3_LO", 0x100018}, {"FENCE3_HI", 0x10001C},
    // 1.6 : topologie GT, lecture SANS forcewake (peut lire 0 si le GT dort ; voir la trace topo pour la lecture sous forcewake)
    {"GEN8_FUSE2 (slices/subslices)", 0x9120}, {"GEN9_EU_DISABLE0", 0x9134}, {"GEN9_EU_DISABLE1", 0x9138},
    {"GEN9_EU_DISABLE2", 0x913C}, {"EU masque A260 (Apple)", 0xA260}, {"EU masque A264 (Apple)", 0xA264},
    {"EU masque A268 (Apple)", 0xA268}, {"GEN8_MCR_SELECTOR", 0xFDC},
    // GT / GTT (lecture sans forcewake : à titre indicatif)
    {"GFX_FLSH_CNTL", 0x101008}, {"GEN6_GDRST", 0x941C}, {"FORCEWAKE_ACK_RENDER", 0x130044},
};

struct Block { const char *name; uint32_t start, end; };
const Block blocks[] {
    {"pipe A / plans",          0x70000, 0x70400},
    {"transcodeur A",           0x60000, 0x60500},
    {"transcodeur EDP",         0x6F000, 0x6F500},
    {"scaler pipe A",           0x68100, 0x68300},
    {"DDI A-C / DP_TP / AUX",   0x64000, 0x64300},
    {"PHY ctl",                 0x64C00, 0x64C40},
    {"power wells / DBUF / DC", 0x45000, 0x45540},
    {"CDCLK / PLL / CLK_SEL",   0x46000, 0x46180},
    {"DE interrupts",           0x44200, 0x44480},
    {"panneau",                 0xC7200, 0xC7220},
    {"BLC",                     0xC8250, 0xC8360},
    {"DE PLL",                  0x6D000, 0x6D020},
    {"fences 0-31",             0x100000, 0x100100},
    {"PHY1 (port A eDP) CL/lanes", 0x162000, 0x163000},
    {"PHY0 (ports B/C)",        0x6C000, 0x6C100},
};

// Instants (s après le chargement du FB) et ce qu'on fait à chacun.
enum : uint8_t { DLight = 1, DFull = 2, DBlocks = 4, DIoreg = 8, DShot = 16 };
struct Step { uint16_t t; uint8_t what; };
const Step steps[] {
    {2, DLight | DFull | DIoreg}, {5, DLight}, {8, DLight}, {12, DLight | DFull},
    {20, DLight | DFull | DBlocks | DIoreg | DShot}, {30, DLight | DFull | DShot}, {45, DLight | DFull | DBlocks},
    {60, DLight | DFull | DIoreg}, {90, DLight}, {120, DLight | DFull | DBlocks | DShot | DIoreg},
    {180, DLight | DFull}, {240, DLight}, {300, DLight | DFull | DBlocks | DIoreg},
};

// --------- état ---------
thread_call_t call {nullptr};
size_t stepIdx {0};
uint64_t t0 {0};
bool shotEnabled {true};
IOPCIDevice *igpu {nullptr};
IOMemoryMap *mmio {nullptr};
volatile uint32_t *regs {nullptr};
size_t mmioLen {0};
uint32_t lastLight[arrsize(lightRegs)] {};
bool haveLast {false};
bool linearWanted {false};   // -glkfblinear
int memLinear {-1};          // -1 inconnu, 0 mémoire tuilée (fence active), 1 mémoire linéaire
thread_call_t fixCall {nullptr};
unsigned fixCount {0};
bool dbufWanted {false};      // -glkfbdbuf
bool preemptCmd {false};      // -glkfbpreemptcmd (1.7.2)
unsigned dbufCount {0};
// 2.2 : diagnostics opt-in (-glkfbdiag). Sans lui, les routes correctives restent posées mais rien n'est tracé ni écrit.
bool diagOn {false};
// 001 (R2) : verrou de sérialisation du diagnostic, déclaré ici parce que ensureMmio() s'en sert.
// Le même IOLock sérialise le despejo manuel (dumpTick) et les étapes automatiques (tick).
IOLock *dumpLock {nullptr};
// 001 (R2) : vrai seulement si le verrou a pu être alloué. Sinon, aucune des nouvelles fonctions n'est
// activée : ni despejo manuel (ni sysctl), ni sections PSR/GAMA/AMOSTRA des étapes automatiques.
bool dumpFeaturesOk {false};
// Trace horodatée, remplie par les wrappers (contexte thread) et le diag.
char *traceBuf {nullptr};
const size_t traceCap = 256 * 1024;
volatile SInt32 traceLen {0};

uint32_t rd(uint32_t off) {
    if (!regs || off + 4 > mmioLen) return 0xDEADBEEF;
    return regs[off / 4];
}

IOPCIDevice *findIgpu() {
    auto e = IORegistryEntry::fromPath("IOService:/AppleACPIPlatformExpert/PCI0@0/AppleACPIPCI/IGPU@2");
    if (e) {
        auto p = OSDynamicCast(IOPCIDevice, e);
        if (p) return p; // reste retenu
        e->release();
    }
    auto it = IOService::getMatchingServices(IOService::serviceMatching("IOPCIDevice"));
    IOPCIDevice *found = nullptr;
    if (it) {
        while (auto o = it->getNextObject()) {
            auto p = OSDynamicCast(IOPCIDevice, o);
            if (p && p->configRead16(0) == 0x8086 && p->configRead8(0x0B) == 0x03) { found = p; found->retain(); break; }
        }
        it->release();
    }
    return found;
}

// 001 (R2) : le travail de ensureMmio, sans verrou. Deux entrées : ensureMmio (qui prend le verrou de
// sérialisation lui-même) et ensureMmioLocked (pour les appelants qui l'ont déjà pris : tick, dumpTick).
bool ensureMmioLocked() {
    if (regs) return true;
    if (!igpu) igpu = findIgpu();
    if (!igpu) { SYSLOG("glkdiag", "IGPU introuvable"); return false; }
    mmio = igpu->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!mmio) { SYSLOG("glkdiag", "map BAR0 impossible"); return false; }
    regs = reinterpret_cast<volatile uint32_t *>(mmio->getVirtualAddress());
    mmioLen = static_cast<size_t>(mmio->getLength());
    SYSLOG("glkdiag", "BAR0 mappe : %lu octets", mmioLen);
    return true;
}

// 001 (R2) : ensureMmio est idempotent sous le verrou de sérialisation : il le prend lui-même, une seule
// fois (les appelants qui ont déjà le verrou — tick, dumpTick — utilisent ensureMmioLocked, sinon
// double prise sur le même IOLock). Sans verrou (allocation impossible), le travail se fait quand même.
bool ensureMmio() {
    if (!dumpLock) return ensureMmioLocked();
    IOLockLock(dumpLock);
    bool ok = ensureMmioLocked();
    IOLockUnlock(dumpLock);
    return ok;
}

unsigned msSinceStart() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    return static_cast<unsigned>(ns / 1000000);
}

void trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void trace(const char *fmt, ...) {
    if (!diagOn) return;
    char line[640];
    int n = snprintf(line, sizeof(line), "%7u ms  ", msSinceStart());
    va_list va; va_start(va, fmt);
    int m = vsnprintf(line + n, sizeof(line) - n, fmt, va);
    va_end(va);
    size_t len = static_cast<size_t>(n) + (m > 0 ? (static_cast<size_t>(m) < sizeof(line) - n ? m : sizeof(line) - n - 1) : 0);
    if (len >= sizeof(line) - 1) len = sizeof(line) - 2;
    line[len++] = '\n';
    SYSLOG("glktrace", "%.*s", static_cast<int>(len - 1), line);
    if (!traceBuf) return;
    SInt32 at = OSAddAtomic(static_cast<SInt32>(len), &traceLen);
    if (at < 0 || static_cast<size_t>(at) + len >= traceCap) return;
    memcpy(traceBuf + at, line, len);
}

int writeFile(const char *kind, unsigned t, void *data, size_t size);
void flushTrace(unsigned t) {
    if (!traceBuf) return;
    size_t len = static_cast<size_t>(traceLen);
    if (len > traceCap) len = traceCap;
    if (len) writeFile("trace.txt", t, traceBuf, len);
}

// État résumé : DBUF / power well 2 / DDI A / plan, pour encadrer chaque appel tracé.
void stateStr(char *out, size_t n) {
    if (!regs) { snprintf(out, n, "(mmio non mappe)"); return; }
    snprintf(out, n, "DBUF %08x PWR2 %08x DDI_A %08x PLANE %08x PIPECONF_EDP %08x PP %08x",
             rd(0x45008), rd(0x45404), rd(0x64000), rd(0x70180), rd(0x7F008), rd(0xC7200));
}

char bootStamp[16] {"0"};   // 1.6 : secondes epoch au démarrage du diag, dans chaque nom de fichier (pas d'écrasement entre boots)

// 001 : un seul endroit écrit un fichier : le nom est construit par l'appelant (étapes automatiques ou
// despejo manuel « m<N> »). La valeur de retour est celle de l'écriture (0 = succès) : le despejo manuel
// ne compte que si le fichier a réellement été écrit.
int writeFilePath(const char *path, void *data, size_t size) {
    int err = FileIO::writeBufferToFile(path, data, size);
    SYSLOG("glkdiag", "%s : %lu octets, err %d", path, size, err);
    return err;
}

int writeFile(const char *kind, unsigned t, void *data, size_t size) {
    char path[112];
    snprintf(path, sizeof(path), "/var/log/glkfb-%s-%03u-%s", bootStamp, t, kind);
    return writeFilePath(path, data, size);
}

void doPci(Text &o) {
    o.add("== PCI IGPU\n");
    o.add("vendor/device %04x/%04x  subsys %08x  rev %02x  class %06x\n",
          igpu->configRead16(0), igpu->configRead16(2), igpu->configRead32(0x2C),
          igpu->configRead8(8), igpu->configRead32(8) >> 8);
    o.add("CMD/STS %08x\n", igpu->configRead32(4));
    for (uint8_t b = 0x10; b <= 0x24; b += 4) o.add("BAR@%02x %08x\n", b, igpu->configRead32(b));
    o.add("GGC(0x50) %08x  BDSM(0x5C) %08x  ASLS(0xFC) %08x\n",
          igpu->configRead32(0x50), igpu->configRead32(0x5C), igpu->configRead32(0xFC));
    o.add("MSI(0xAC..) %08x %08x %08x\n", igpu->configRead32(0xAC), igpu->configRead32(0xB0), igpu->configRead32(0xB4));
}

void doLight(Text &o, unsigned t) {
    // Ligne de balayage deux fois : si elle bouge, le pipe tourne.
    uint32_t dsl1 = rd(0x70000), fc1 = rd(0x70040);
    IODelay(2000);
    uint32_t dsl2 = rd(0x70000), fc2 = rd(0x70040);
    o.add("== LIGHT t=%u  pipe A : DSL %u -> %u, frames %u -> %u (%s)\n", t, dsl1 & 0x1FFF, dsl2 & 0x1FFF, fc1, fc2,
          (dsl1 != dsl2 || fc1 != fc2) ? "VIVANT" : "FIGE");
    SYSLOG("glkdiag", "t=%u pipeA DSL %u->%u frames %u->%u", t, dsl1 & 0x1FFF, dsl2 & 0x1FFF, fc1, fc2);
    for (size_t i = 0; i < arrsize(lightRegs); i++) {
        uint32_t v = rd(lightRegs[i].off);
        bool ch = haveLast && v != lastLight[i];
        o.add("%-28s %06x = %08x%s\n", lightRegs[i].name, lightRegs[i].off, v, ch ? "  *CHANGE*" : "");
        if (!haveLast || ch)
            SYSLOG("glkdiag", "t=%u %s = %08x%s", t, lightRegs[i].name, v, ch ? " (change)" : "");
        lastLight[i] = v;
    }
    haveLast = true;
}

// 001 : géométrie du plan primaire 1A (pitch, tiling, lignes). Calculée une seule fois : doFull, doShot,
// doPhysShot et l'échantillon de pixels s'en servent (le calcul était répété dans les trois premiers).
struct PlaneGeom {
    uint32_t ctl {0};        // PLANE_CTL_1_A
    uint32_t strideReg {0};  // PLANE_STRIDE_1_A
    uint32_t sizeReg {0};    // PLANE_SIZE_1_A
    uint32_t surf {0};       // PLANE_SURF_1_A (adresse GFX de la surface)
    uint32_t offset {0};     // PLANE_OFFSET_1_A
    unsigned tiling {0};     // (ctl >> 10) & 7 : 0 linéaire, 1 X-tiled, 4 Y-tiled, 5 Yf-tiled
    unsigned unit {0};       // unité du stride en octets (64 / 512 / 128)
    unsigned strideUnits {0};
    unsigned width {0}, height {0};
    size_t pitch {0};        // octets par ligne
    size_t rows {0};         // lignes occupées (arrondies à 8 lignes pour le X-tiled, 32 pour le Y-tiled)
    size_t bytes {0};        // taille de la surface balayée
    bool enabled {false};
};

PlaneGeom planeGeom() {
    PlaneGeom g;
    g.ctl = rd(0x70180);
    g.strideReg = rd(0x70188);
    g.sizeReg = rd(0x70190);
    g.surf = rd(0x7019C);
    g.offset = rd(0x701A4);
    g.tiling = (g.ctl >> 10) & 7;
    g.unit = g.tiling == 0 ? 64 : (g.tiling == 1 ? 512 : 128);
    g.strideUnits = g.strideReg & 0x3FF;
    g.pitch = g.strideUnits * g.unit;
    g.width = (g.sizeReg & 0x1FFF) + 1;
    g.height = ((g.sizeReg >> 16) & 0x1FFF) + 1;
    // Une surface Y-tilée s'étend sur des bandes de 32 lignes, X-tilée sur des bandes de 8 lignes
    // (la tuile X fait 4 Ko = 512 octets x 8 lignes) : on arrondit la hauteur sur la bande.
    g.rows = g.tiling == 0 ? g.height :
             g.tiling == 1 ? ((g.height + 7) / 8) * 8 : ((g.height + 31) / 32) * 32;
    g.bytes = g.pitch * g.rows;
    g.enabled = (g.ctl >> 31) & 1;
    return g;
}

void doFull(Text &o) {
    o.add("== REGISTRES\n");
    for (auto &r : fullRegs) o.add("%-30s %06x = %08x\n", r.name, r.off, rd(r.off));
    // Décodage du plan primaire
    PlaneGeom g = planeGeom();
    static const char *fmts[16] {"RGB565?", "?", "?", "?", "XRGB8888", "?", "XRGB2101010", "?", "YUV422", "?", "XRGB16161616F", "?", "NV12", "?", "?", "?"};
    static const char *tiles[8] {"linear", "X-tiled", "?", "?", "Y-tiled", "Yf-tiled", "?", "?"};
    o.add("-- PLAN 1A : enable=%u format=%u(%s) tiling=%u(%s) rot=%u alpha=%u ordre_RGBX=%u\n",
          g.ctl >> 31, (g.ctl >> 24) & 0xF, fmts[(g.ctl >> 24) & 0xF], g.tiling, tiles[g.tiling], g.ctl & 3, (g.ctl >> 4) & 3, (g.ctl >> 20) & 1);
    o.add("-- taille %ux%u, stride %u unites = %u octets (%u px a 4 o), surf %08x, offset x=%u y=%u\n",
          g.width, g.height, g.strideUnits, static_cast<unsigned>(g.pitch), static_cast<unsigned>(g.pitch / 4), g.surf,
          g.offset & 0x1FFF, (g.offset >> 16) & 0x1FFF);
    uint32_t ht = rd(0x6F000), vt = rd(0x6F00C), hta = rd(0x60000), vta = rd(0x6000C), src = rd(0x6001C);
    o.add("-- PIPESRC_A %ux%u ; EDP htotal %u hactive %u vtotal %u vactive %u ; A htotal %u hactive %u vtotal %u vactive %u\n",
          ((src >> 16) & 0x1FFF) + 1, (src & 0xFFF) + 1,
          ((ht >> 16) & 0x1FFF) + 1, (ht & 0x1FFF) + 1, ((vt >> 16) & 0x1FFF) + 1, (vt & 0x1FFF) + 1,
          ((hta >> 16) & 0x1FFF) + 1, (hta & 0x1FFF) + 1, ((vta >> 16) & 0x1FFF) + 1, (vta & 0x1FFF) + 1);
    uint32_t fe = rd(0x6F400), fa = rd(0x60400);
    o.add("-- TRANS_DDI_FUNC_CTL EDP %08x (enable %u, port %u, mode %u, bpc %u, input pipe %u, lanes %u) ; A %08x (enable %u, port %u)\n",
          fe, fe >> 31, (fe >> 28) & 7, (fe >> 24) & 7, (fe >> 20) & 7, (fe >> 12) & 7, ((fe >> 1) & 7) + 1, fa, fa >> 31, (fa >> 28) & 7);
    uint32_t pp = rd(0xC7200), blc = rd(0xC8250), fr = rd(0xC8254), du = rd(0xC8258);
    o.add("-- panneau PP_STATUS %08x (on %u) ; BLC ctl %08x (enable %u) freq %u duty %u (%u%%)\n",
          pp, pp >> 31, blc, blc >> 31, fr, du, fr ? (unsigned)((uint64_t)du * 100 / fr) : 0);
}

// 001 : état du PSR. Noms d'état de l'i915 v4.19 : 0 IDLE, 1 SRDONACK, 2 SRDENT, 3 BUFOFF, 4 BUFON,
// 5 AUXACK, 6 SRDOFFACK ; l'état 7 n'a pas de nom connu ("?"). On affiche aussi la valeur brute.
const char *psrStateName(unsigned v) {
    switch (v) {
    case 0: return "IDLE";
    case 1: return "SRDONACK";
    case 2: return "SRDENT";
    case 3: return "BUFOFF";
    case 4: return "BUFON";
    case 5: return "AUXACK";
    case 6: return "SRDOFFACK";
    default: return "?";
    }
}

// 001 : PSR (Panel Self Refresh) du transcodeur EDP. Les registres sont ceux de l'i915 (base BDW_EDP_PSR =
// 0x6F800). Lecture seule : ce plugin n'active ni ne désactive le PSR, et ne fait aucune transaction AUX/DPCD.
void doPsr(Text &o) {
    static const struct { const char *name; uint32_t off; } psrRegs[] {
        {"EDP_PSR_CTL", 0x6F800}, {"EDP_PSR_AUX_CTL", 0x6F810}, {"EDP_PSR_STATUS", 0x6F840},
        {"EDP_PSR_PERF_CNT", 0x6F844}, {"EDP_PSR_DEBUG", 0x6F860}, {"PSR2_CTL", 0x6F900},
        {"PSR2_STATUS", 0x6F940}, {"EDP_PSR_IMR", 0x64834}, {"EDP_PSR_IIR", 0x64838},
    };
    o.add("== PSR (transcodeur EDP)\n");
    for (auto &r : psrRegs) o.add("%-16s %06x = %08x\n", r.name, r.off, rd(r.off));
    uint32_t ctl = rd(0x6F800), aux = rd(0x6F810), st = rd(0x6F840), perf = rd(0x6F844), p2 = rd(0x6F900);
    unsigned state = (st >> 29) & 7;
    o.add("-- PSR_CTL : actif=%u (bit 31), single frame=%u (bit 30)\n", ctl >> 31, (ctl >> 30) & 1);
    // AUX_CTL : valeur brute seulement (le bit 26 n'est pas « AUX actif », on ne conclut rien dessus).
    o.add("-- PSR_AUX_CTL : %08x (valeur brute)\n", aux);
    o.add("-- PSR_STATUS : état=%u (%s) [bits 31:29]\n", state, psrStateName(state));
    o.add("-- PSR_PERF_CNT : compteur=%u [bits 23:0]\n", perf & 0xFFFFFF);
    o.add("-- PSR2_CTL : actif=%u (bit 31) ; PSR2_STATUS %08x\n", p2 >> 31, rd(0x6F940));
}

// 001 : table de gama du pipe A. GAMMA_MODE_A (masque 0x3) donne le mode (0 = 8 bits, 1 = 10 bits,
// 2 = 12 bits, 3 = split). La table héritée (256 entrées) est lue directement en 0x4A000 ; la table
// de précision est lue par le couple PREC_PAL_INDEX_A / PREC_PAL_DATA_A avec auto-incrément (bit 15 de
// l'index). Seule écriture : PREC_PAL_INDEX_A, dont la valeur est sauvegardée puis restaurée (contrôlé ici).
// La profondeur de la table de précision suit le mode (8 bits -> 256 entrées, 10 bits -> 1024, 12 bits ->
// 4096 ; split -> 1024).
void doGamma(Text &o) {
    uint32_t modeReg = rd(0x4A480);
    unsigned mode = modeReg & 0x3;
    const char *modeName = mode == 0 ? "8 bits" : mode == 1 ? "10 bits" :
                           mode == 2 ? "12 bits" : mode == 3 ? "split" : "inconnu";
    unsigned precEntries = mode == 0 ? 256 : mode == 1 ? 1024 : mode == 2 ? 4096 : 1024;
    o.add("== GAMA (pipe A)\n");
    o.add("GAMMA_MODE_A        4a480 = %08x (mode %u : %s)\n", modeReg, mode, modeName);
    uint32_t cc = rd(0x701CC);
    o.add("PLANE_COLOR_CTL_1_A 701cc = %08x (PIPE_GAMMA_ENABLE=%u bit 30, PIPE_CSC_ENABLE=%u bit 23, PLANE_GAMMA_DISABLE=%u bit 13)\n",
          cc, (cc >> 30) & 1, (cc >> 23) & 1, (cc >> 13) & 1);
    o.add("CSC_MODE_A          49028 = %08x (mode CSC)\n", rd(0x49028));
    o.add("PIPE_BOTTOM_COLOR_A 70034 = %08x (couleur du bas du pipe)\n", rd(0x70034));

    // Table héritée : 256 entrées lues directement (aucune écriture).
    uint32_t lo = 0xFFFFFFFF, hi = 0, e0 = 0, eq1 = 0, eq2 = 0, eq3 = 0, elast = 0;
    unsigned zeros = 0;
    for (unsigned i = 0; i < 256; i++) {
        uint32_t v = rd(0x4A000 + i * 4);
        if (v < lo) lo = v;
        if (v > hi) hi = v;
        if (!v) zeros++;
        if (i == 0) e0 = v;
        else if (i == 64) eq1 = v;
        else if (i == 128) eq2 = v;
        else if (i == 192) eq3 = v;
        else if (i == 255) elast = v;
    }
    o.add("-- table héritée (256 entrées à 4a000) : min %08x, max %08x, entrées nulles %u/256\n", lo, hi, zeros);
    o.add("-- entrées : 0=%08x 1/4=%08x 1/2=%08x 3/4=%08x dernière=%08x\n", e0, eq1, eq2, eq3, elast);
    if (lo == 0 && hi == 0) o.add("GAMA PRETA (table héritée : toutes les entrées valent 0)\n");

    // Table de précision : les deux registres doivent être dans BAR0, sinon on n'écrit rien du tout
    // (une écriture hors BAR0 serait un accès mémoire invalide).
    if (!regs || 0x4A400 + 4 > mmioLen || 0x4A404 + 4 > mmioLen) {
        o.add("-- table de précision : BAR0 court (PREC_PAL_INDEX_A 4a400 / PREC_PAL_DATA_A 4a404 hors du BAR0 de %lu octets) : lecture impossible\n",
              static_cast<unsigned long>(mmioLen));
        SYSLOG("glkdiag", "table de précision : BAR0 court (%lu octets), lecture annulée", static_cast<unsigned long>(mmioLen));
        return;
    }
    // Table de précision : auto-incrément (bit 15 de l'index). L'index est restauré après la lecture.
    uint32_t saved = rd(0x4A400);
    regs[0x4A400 / 4] = 0x8000;          // index 0 + auto-incrément
    uint32_t plo = 0xFFFFFFFF, phi = 0, p0 = 0, p1 = 0, p2 = 0, p3 = 0, plast = 0;
    unsigned pzeros = 0;
    for (unsigned i = 0; i < precEntries; i++) {
        uint32_t v = rd(0x4A404);
        if (v < plo) plo = v;
        if (v > phi) phi = v;
        if (!v) pzeros++;
        if (i == 0) p0 = v;
        else if (i == precEntries / 4) p1 = v;
        else if (i == precEntries / 2) p2 = v;
        else if (i == 3 * precEntries / 4) p3 = v;
        else if (i == precEntries - 1) plast = v;
    }
    uint32_t after = rd(0x4A400);        // l'index a dû auto-incrémenter
    regs[0x4A400 / 4] = saved;           // restauration
    uint32_t restored = rd(0x4A400);
    o.add("-- table de précision (%u entrées via PREC_PAL, mode %u) : min %08x, max %08x, entrées nulles %u/%u\n",
          precEntries, mode, plo, phi, pzeros, precEntries);
    o.add("-- entrées : 0=%08x 1/4=%08x 1/2=%08x 3/4=%08x dernière=%08x\n", p0, p1, p2, p3, plast);
    if (plo == 0 && phi == 0) o.add("GAMA PRETA (table de précision : toutes les entrées valent 0)\n");
    o.add("-- PREC_PAL_INDEX_A : avant %08x, après lecture %08x, restauré %08x (%s)\n", saved, after, restored,
          saved == restored ? "identique" : "DIFFÉRENT");
}

void doFences(Text &o) {
    o.add("== FENCES (gen6+ : bit0 valide, bit1 Y-tile, [31:12] debut, [63:44] fin, pitch [43:32] en 128 o - 1)\n");
    for (unsigned i = 0; i < 32; i++) {
        uint64_t f = (static_cast<uint64_t>(rd(0x100004 + i * 8)) << 32) | rd(0x100000 + i * 8);
        if (!f) continue;
        uint32_t lo = static_cast<uint32_t>(f), hi = static_cast<uint32_t>(f >> 32);
        o.add("FENCE%-2u %016llx valide %u %s debut %08x fin %08x pitch %u o\n", i, f, lo & 1, (lo & 2) ? "Y" : "X",
              lo & 0xFFFFF000U, (hi & 0xFFFFF000U) | 0xFFF, (((hi >> 0) & 0xFFF) + 1) * 128);
    }
}

void doBlocks(Text &o) {
    o.add("== BLOCS BRUTS\n");
    for (auto &b : blocks) {
        o.add("-- %s %06x..%06x\n", b.name, b.start, b.end);
        for (uint32_t a = b.start; a < b.end; a += 32) {
            o.add("%06x:", a);
            for (uint32_t k = 0; k < 32; k += 4) o.add(" %08x", rd(a + k));
            o.add("\n");
        }
    }
}

uint64_t pte(uint32_t gfxAddr) {
    // GGTT : moitié haute de BAR0 (gen8+ : BAR0 = 16 Mo, GTT à +8 Mo), entrées de 64 bits.
    uint32_t base = static_cast<uint32_t>(mmioLen / 2);
    uint32_t idx = gfxAddr >> 12;
    uint32_t off = base + idx * 8;
    if (off + 8 > mmioLen) return ~0ULL;
    return (static_cast<uint64_t>(regs[off / 4 + 1]) << 32) | regs[off / 4];
}

void doGtt(Text &o) {
    uint32_t surf = rd(0x7019C) & ~0xFFFU;
    uint32_t live = rd(0x701AC) & ~0xFFFU;
    uint32_t bdsm = igpu->configRead32(0x5C) & ~0xFFFFFU;
    o.add("== GGTT (base BAR0+%lx) BDSM %08x\n", mmioLen / 2, bdsm);
    uint32_t probes[] {surf, surf + 0x1000, surf + 0x2000, surf + 0x10000, surf + 0x100000, surf + 0x400000, surf + 0x7E9000, live, 0, 0x1000};
    for (auto a : probes) {
        uint64_t e = pte(a);
        o.add("PTE[gfx %08x] = %016llx (phys %010llx, valid %llu)%s\n", a, e, e & 0x7FFFFFF000ULL, e & 1,
              ((e & 0x7FFFFFF000ULL) >= bdsm && bdsm) ? " [dans stolen]" : "");
    }
}

// 001 : échantillon de 64 pixels (grille 8x8) de la surface affichée. Chaque pixel est traduit par la PTE de
// la GGTT (pte()) ; seule la page de 4 Ko qui le contient est mappée (kIOMapInhibitCache). Lecture seule :
// ni le plan, ni la mémoire, ni les registres ne sont modifiés.
void doSample(Text &o) {
    PlaneGeom g = planeGeom();
    unsigned format = (g.ctl >> 24) & 0xF;
    // PLANE_CTL bit 20 : ordre des canaux. 1 = RGBX (R en byte 0, format XBGR8888), 0 = BGRX (R en byte 2,
    // format XRGB8888).
    bool rgbx = ((g.ctl >> 20) & 1) != 0;
    // PLANE_OFFSET_1_A : position du plan (x bits 12:0, y bits 28:16), appliquée aux coordonnées avant
    // le calcul du décalage dans la surface.
    uint64_t ox = g.offset & 0x1FFFULL;
    uint64_t oy = (g.offset >> 16) & 0x1FFFULL;
    o.add("== AMOSTRA (64 pixels de la surface affichée)\n");
    o.add("-- plan 1A : surf %08x, pitch %u octets, tiling %u, taille %ux%u, format %u, offset x=%u y=%u, ordre RGBX=%u\n",
          static_cast<unsigned>(g.surf & ~0xFFFU), static_cast<unsigned>(g.pitch), g.tiling, g.width, g.height, format,
          static_cast<unsigned>(ox), static_cast<unsigned>(oy), rgbx ? 1U : 0U);
    if (!g.enabled) {
        o.add("-- plan désactivé (PLANE_CTL_1_A bit 31 = 0) : aucune lecture mémoire\n");
        return;
    }
    if (format != 4) {
        o.add("-- format de plan %u : échantillon non supporté (seul le format 4, 8888, l'est)\n", format);
        return;
    }
    if (!g.width || !g.height || !g.pitch) {
        o.add("-- dimensions nulles : échantillon impossible\n");
        return;
    }
    if (g.tiling != 0 && g.tiling != 1) {
        o.add("-- tiling %u : échantillon non supporté (linéaire et X-tiled seulement)\n", g.tiling);
        return;
    }
    if (!regs || !mmioLen) {
        o.add("-- BAR0 non mappé : échantillon impossible\n");
        return;
    }

    uint32_t pixels[64] {};
    bool lu[64] {};
    unsigned black = 0, illegible = 0;
    uint64_t sumR = 0, sumG = 0, sumB = 0;
    // PLANE_SURF_1_A est aligné sur la page (les 12 bits de poids faible sont ignorés).
    uint64_t surf = g.surf & ~0xFFFULL;

    // Une seule page mappée à la fois : on garde la dernière (les pixels voisins partagent souvent la page).
    uint64_t cachedPhys = 0;
    uint8_t *cachedVirt = nullptr;
    IOMemoryDescriptor *cachedMd = nullptr;
    IOMemoryMap *cachedMap = nullptr;

    for (unsigned r = 0; r < 8; r++) {
        for (unsigned c = 0; c < 8; c++) {
            // Centre de chaque case de la grille 8x8 (évite le bord de la surface).
            unsigned x = (g.width * (2 * c + 1)) / 16;
            unsigned y = (g.height * (2 * r + 1)) / 16;
            if (x >= g.width) x = g.width - 1;
            if (y >= g.height) y = g.height - 1;
            // PLANE_OFFSET_1_A est appliqué aux coordonnées avant le calcul du décalage dans la surface.
            uint64_t px = x + ox, py = y + oy;
            unsigned i = r * 8 + c;
            // 001 (R2) : bornes de la surface, offset du plan compris. La colonne doit tenir dans le pitch
            // (px * 4 < pitch : sinon le pixel lu n'est pas dans la ligne affichée) et la ligne (py = oy + y)
            // doit rester dans les lignes de la géométrie (py < lignes). Sinon : pixel illisible, rien n'est lu.
            if (px * 4 >= g.pitch || py >= g.rows) {
                illegible++;
                continue;
            }
            // Calcul en 64 bits : le décalage peut déborder l'espace d'adressage 32 bits.
            uint64_t off;
            if (g.tiling == 0) {
                off = py * g.pitch + px * 4;
            } else {
                // X-tiled : tuiles de 4 Ko (512 octets x 8 lignes) ; une bande de 8 lignes fait 8 x pitch.
                off = (py / 8) * g.pitch * 8 + (px / 128) * 4096 + (py % 8) * 512 + (px % 128) * 4;
            }
            // Décalage hors surface (pitch x lignes) ou débordement d'adresse : pixel illisible.
            if (off >= g.bytes || surf + off > 0xFFFFFFFFULL) {
                illegible++;
                continue;
            }
            uint64_t gfx = surf + off;
            uint32_t inPage = static_cast<uint32_t>(gfx & 0xFFFU);
            uint64_t e = pte(static_cast<uint32_t>(gfx & ~0xFFFULL));
            uint32_t v = 0;
            bool ok = false;
            // Page absente de la GGTT (bit 0 = 0) ou adresse physique hors mémoire : pixel illisible.
            if (e != ~0ULL && (e & 1)) {
                uint64_t phys = e & 0x7FFFFFF000ULL;
                if (phys && phys < 0x1000000000ULL) {
                    if (phys != cachedPhys) {
                        if (cachedMap) { cachedMap->release(); cachedMap = nullptr; }
                        if (cachedMd) { cachedMd->release(); cachedMd = nullptr; }
                        cachedVirt = nullptr;
                        cachedPhys = 0;
                        auto md = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(phys), 4096, kIODirectionIn);
                        if (md) {
                            auto mp = md->map(kIOMapInhibitCache);
                            if (mp) {
                                cachedMd = md;
                                cachedMap = mp;
                                cachedPhys = phys;
                                cachedVirt = reinterpret_cast<uint8_t *>(mp->getVirtualAddress());
                            } else {
                                md->release();
                            }
                        }
                    }
                    if (cachedVirt) {
                        v = *reinterpret_cast<const volatile uint32_t *>(cachedVirt + inPage);
                        ok = true;
                    }
                }
            }
            if (!ok) {
                illegible++;
                lu[i] = false;
            } else {
                lu[i] = true;
                pixels[i] = v;
                if ((v & 0x00FFFFFF) == 0) black++;   // noir : on ignore le byte haut (X)
                // PLANE_CTL bit 20 : 0 = ordre BGRX (XRGB8888 : octets B,G,R,X), 1 = ordre RGBX
                // (XBGR8888 : octets R,G,B,X). Le mot 32 bits est lu en petit-boutiste.
                sumR += rgbx ? (v & 0xFF) : ((v >> 16) & 0xFF);
                sumG += (v >> 8) & 0xFF;
                sumB += rgbx ? ((v >> 16) & 0xFF) : (v & 0xFF);
            }
        }
    }
    if (cachedMap) cachedMap->release();
    if (cachedMd) cachedMd->release();

    for (unsigned r = 0; r < 8; r++) {
        o.add("-- ");
        for (unsigned c = 0; c < 8; c++) {
            unsigned i = r * 8 + c;
            if (lu[i]) o.add("%08x ", pixels[i]);
            else o.add("%s ", "  ------");
        }
        o.add("\n");
    }
    unsigned lus = 64 - illegible;
    o.add("-- %u pixels lus, %u illisibles (PTE absente, adresse hors mémoire, colonne hors pitch, ligne hors des lignes de la géométrie ou débordement), %u noirs (0x000000, byte haut ignoré)\n",
          lus, illegible, black);
    if (lus)
        o.add("-- moyenne R=%u G=%u B=%u\n", static_cast<unsigned>(sumR / lus), static_cast<unsigned>(sumG / lus),
              static_cast<unsigned>(sumB / lus));
    if (black == 64)
        o.add("IMAGEM PRETA NA MEMORIA (les 64 pixels valent 0x000000)\n");
    else if (black)
        o.add("-- image partiellement noire (%u pixels noirs sur 64)\n", black);
}

// 001 : despejo à la demande. La sysctl debug.glkfb.dump (écriture : root seulement) planifie un despejo
// complet dans un thread_call (jamais dans le contexte de la sysctl). Un seul despejo à la fois : une
// écriture pendant un despejo est ignorée (message dans le journal).
thread_call_t dumpCall {nullptr};
volatile SInt32 dumpBusy {0};      // 1 pendant un despejo (test-and-set par OSCompareAndSwap)
volatile SInt32 dumpCount {0};     // despejos manuels terminés (fichier écrit avec succès)
volatile unsigned dumpSeq {0};    // numéro du despejo demandé (nom du fichier)

// 001 : le même IOLock sérialise le despejo manuel et les étapes automatiques (tick) : sans lui, les deux
// despejos pourraient se croiser (registres lus à mi-parcours, fichiers écrits en même temps).
// (le verrou lui-même est déclaré plus haut, avec l'état : ensureMmio() s'en sert)

void dumpTick(thread_call_param_t, thread_call_param_t) {
    unsigned n = dumpSeq;
    SYSLOG("glkdiag", "despejo manuel %u : début", n);
    // 001 (R2) : sans le verrou de sérialisation, le despejo manuel n'a pas lieu (dans ce cas la sysctl
    // n'est même pas enregistrée : c'est une garde, pas un chemin normal).
    if (!dumpLock) {
        SYSLOG("glkdiag", "despejo manuel %u : pas de verrou de sérialisation, despejo annulé", n);
        OSCompareAndSwap(1, 0, &dumpBusy);
        return;
    }
    // Même verrou que tick() : le despejo manuel ne croise pas une étape automatique.
    IOLockLock(dumpLock);
    bool written = false;
    // ensureMmioLocked : le verrou est déjà pris (pas de double prise).
    if (ensureMmioLocked()) {
        Text o;
        if (o.init(512 * 1024)) {
            o.add("glkdiag GLKFBPatch despejo manuel %u (%u ms après le chargement du FB KBL)\n", n, msSinceStart());
            if (igpu) doPci(o);
            doFull(o);
            doGtt(o);
            doFences(o);
            doPsr(o);
            doGamma(o);
            doSample(o);
            char path[112];
            snprintf(path, sizeof(path), "/var/log/glkfb-%s-m%u-regs.txt", bootStamp, n);
            written = (writeFilePath(path, o.buf, o.len) == 0);
            o.free();
        }
    } else {
        SYSLOG("glkdiag", "despejo manuel %u : BAR0 indisponible", n);
    }
    IOLockUnlock(dumpLock);
    // Le compteur ne bouge que si le fichier a été écrit : on ne compte que des despejos exploitables.
    if (written) OSAddAtomic(1, &dumpCount);
    // Libération de l'occupation dans tous les cas (despejo réussi ou non).
    OSCompareAndSwap(1, 0, &dumpBusy);
    SYSLOG("glkdiag", "despejo manuel %u : %s (%d despejos)", n, written ? "terminé" : "échec d'écriture",
           static_cast<int>(OSAddAtomic(0, &dumpCount)));
}

// 001 : sysctl debug.glkfb.dump. Écriture (root seulement) = demande de despejo, lecture = nombre de
// despejos manuels déjà faits.
int sysctlDump(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    // Le XNU renseigne newfunc aussi pour une lecture : c'est newptr qui distingue les deux
    // (USER_ADDR_NULL = lecture).
    if (req->newptr != USER_ADDR_NULL) {
        // Écriture : root obligatoire (CTLFLAG_RW sans CTLFLAG_ANYBODY, plus ce contrôle explicite).
        // proc_suser() vaut 0 pour un processus root : on refuse dès que la valeur est différente de 0.
        if (!req->p || proc_suser(req->p) != 0) {
            SYSLOG("glkdiag", "sysctl debug.glkfb.dump : écriture refusée (root requis)");
            return EPERM;
        }
        int32_t v = 0;
        if (SYSCTL_IN(req, &v, sizeof(v)) != 0) {
            SYSLOG("glkdiag", "sysctl debug.glkfb.dump : lecture de la valeur impossible");
            return EINVAL;
        }
        if (v <= 0) {
            SYSLOG("glkdiag", "sysctl debug.glkfb.dump : valeur %d ignorée (il faut un entier > 0)", v);
            return 0;
        }
        if (!dumpCall) {
            SYSLOG("glkdiag", "sysctl debug.glkfb.dump : aucun thread_call disponible");
            return ENOENT;
        }
        // Test-and-set atomique (OSCompareAndSwap renvoie vrai si l'échange a eu lieu) : un despejo à la fois.
        if (!OSCompareAndSwap(0, 1, &dumpBusy)) {
            SYSLOG("glkdiag", "sysctl debug.glkfb.dump : un despejo est déjà en cours, demande %d ignorée", v);
            return 0;
        }
        dumpSeq = static_cast<unsigned>(v);
        thread_call_enter_delayed(dumpCall, mach_absolute_time() + 1000000);   // ~1 ms
        SYSLOG("glkdiag", "sysctl debug.glkfb.dump : despejo manuel %d demandé", v);
        return 0;
    }
    // Lecture : combien de despejos manuels ont été faits.
    int32_t v = static_cast<int32_t>(OSAddAtomic(0, &dumpCount));
    return SYSCTL_OUT(req, &v, sizeof(v));
}

// 001 : la sysctl n'existe qu'avec -glkfbdiag (jamais avec -glkfbnodiag, jamais sans diagnostic).
// Enregistrée à la main (sysctl_register_oid) : le MIB n'a pas de « linker set » dans ce SDK.
// Le nom est debug.glkfb.dump : un nœud « glkfb » sous « debug », puis l'OID « dump » sous ce nœud.
SYSCTL_NODE(_debug, OID_AUTO, glkfb, CTLFLAG_RD, nullptr, "GLKFBPatch : diagnostic de l'affichage");
SYSCTL_PROC(_debug_glkfb, OID_AUTO, dump, CTLTYPE_INT | CTLFLAG_RW, nullptr, 0, sysctlDump, "I",
            "GLKFBPatch : despejo de diagnostic à la demande (écriture : root)");

void dumpSysctlInstall() {
    static bool done {false};
    if (done) return;
    done = true;
    dumpCall = thread_call_allocate(dumpTick, nullptr);
    if (!dumpCall) {
        SYSLOG("glkdiag", "thread_call du despejo manuel : allocation impossible");
        return;
    }
    // Le nœud d'abord, puis l'OID « dump » qui se rattache à lui (l'ordre compte).
    sysctl_register_oid(&sysctl__debug_glkfb);
    sysctl_register_oid(&sysctl__debug_glkfb_dump);
    SYSLOG("glkdiag", "sysctl debug.glkfb.dump enregistrée (écriture : root seulement)");
}

void serializeEntry(Text &o, IORegistryEntry *e, int depth) {
    if (!e || depth > 3) return;
    char path[256]; int len = sizeof(path);
    path[0] = 0;
    e->getPath(path, &len, gIOServicePlane);
    o.add("\n##### %s (classe %s)\n", path, e->getMetaClass()->getClassName());
    auto props = e->dictionaryWithProperties();
    if (props) {
        // 1.5.1 : on retire les propriétés calculées à la sérialisation (OSSerializer), p. ex. PerformanceStatistics
        // de l'accélérateur : IGAccelStatistics::writePerformanceStats divise par zéro tôt au boot (panique fb8).
        auto keys = OSCollectionIterator::withCollection(props);
        if (keys) {
            const OSSymbol *skip[32]; unsigned ns = 0;
            while (auto k = OSDynamicCast(OSSymbol, keys->getNextObject()))
                if (ns < 32 && OSDynamicCast(OSSerializer, props->getObject(k))) skip[ns++] = k;
            for (unsigned i = 0; i < ns; i++) { o.add("  [propriete calculee omise : %s]\n", skip[i]->getCStringNoCopy()); props->removeObject(skip[i]); }
            keys->release();
        }
        auto s = OSSerialize::withCapacity(4096);
        if (s) {
            if (props->serialize(s)) o.raw(s->text(), s->getLength() ? s->getLength() - 1 : 0);
            s->release();
        }
        props->release();
    }
    auto it = e->getChildIterator(gIOServicePlane);
    if (it) {
        while (auto c = OSDynamicCast(IORegistryEntry, it->getNextObject())) serializeEntry(o, c, depth + 1);
        it->release();
    }
}

void doShot(unsigned t) {
    PlaneGeom g = planeGeom();
    uint32_t surf = g.surf & ~0xFFFU;
    size_t pitch = g.pitch, rows = g.rows, bytes = g.bytes;
    if (!g.enabled || !pitch || bytes > 16 * 1024 * 1024) {
        SYSLOG("glkdiag", "capture ignoree : plan %s, pitch %lu, %lu octets", g.enabled ? "actif" : "inactif", pitch, bytes);
        return;
    }
    auto ap = igpu->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
    if (!ap) { SYSLOG("glkdiag", "map BAR2 (aperture) impossible"); return; }
    if (surf + bytes > ap->getLength()) {
        SYSLOG("glkdiag", "surface %08x+%lu hors aperture (%llu)", surf, bytes, ap->getLength());
        ap->release();
        return;
    }
    auto buf = static_cast<uint8_t *>(IOMalloc(bytes + 64));
    if (!buf) { ap->release(); return; }
    // En-tête de 64 octets pour l'outil d'analyse.
    memset(buf, 0, 64);
    uint32_t hdr[8] {0x4B4C4731 /* 'GLK1' */, g.ctl, g.strideReg, g.sizeReg, surf, (uint32_t)pitch, (uint32_t)rows, g.offset};
    memcpy(buf, hdr, sizeof(hdr));
    auto src = reinterpret_cast<volatile uint32_t *>(ap->getVirtualAddress() + surf);
    auto dst = reinterpret_cast<uint32_t *>(buf + 64);
    for (size_t i = 0; i < bytes / 4; i++) dst[i] = src[i];
    ap->release();
    writeFile("shot.bin", t, buf, bytes + 64);
    IOFree(buf, bytes + 64);
}

// Lit la surface directement en mémoire physique (adresse donnée par la PTE GGTT), sans passer par l'aperture.
// Compare avec la lecture via l'aperture : identiques = pas de fence (mémoire linéaire si le contenu est une image propre).
void doPhysShot(unsigned t) {
    PlaneGeom g = planeGeom();
    uint32_t surf = g.surf & ~0xFFFU;
    size_t pitch = g.pitch, rows = g.rows, bytes = g.bytes;
    if (!g.enabled || !pitch || bytes > 16 * 1024 * 1024) return;
    // Pages physiques contiguës ? On vérifie la PTE de début et de fin.
    uint64_t p0 = pte(surf) & 0x7FFFFFF000ULL, p1 = pte(surf + static_cast<uint32_t>(bytes) - 0x1000) & 0x7FFFFFF000ULL;
    bool contig = p1 == p0 + bytes - 0x1000;
    SYSLOG("glkdiag", "capture physique : surf %08x -> phys %010llx..%010llx (%s)", surf, p0, p1, contig ? "contigu" : "NON contigu");
    if (!p0 || !contig) return;
    auto md = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(p0), bytes, kIODirectionIn);
    if (!md) { SYSLOG("glkdiag", "withPhysicalAddress echoue"); return; }
    auto map = md->map(kIOMapInhibitCache);
    if (!map) { md->release(); SYSLOG("glkdiag", "map physique echoue"); return; }
    auto buf = static_cast<uint8_t *>(IOMalloc(bytes + 64));
    if (buf) {
        memset(buf, 0, 64);
        uint32_t hdr[8] {0x4B4C4731, g.ctl, g.strideReg, g.sizeReg, surf, (uint32_t)pitch, (uint32_t)rows, g.offset};
        memcpy(buf, hdr, sizeof(hdr));
        auto src = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        auto dst = reinterpret_cast<uint32_t *>(buf + 64);
        for (size_t i = 0; i < bytes / 4; i++) dst[i] = src[i];
        // Comparaison avec l'aperture sur les 256 premiers Ko (le premier rang de tuiles X fait 8 lignes x 7680 o = 60 Ko).
        auto ap = igpu->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
        if (ap) {
            auto a = reinterpret_cast<volatile uint32_t *>(ap->getVirtualAddress() + surf);
            size_t n = (bytes < 256 * 1024 ? bytes : 256 * 1024) / 4, diff = 0;
            for (size_t i = 0; i < n; i++) if (a[i] != dst[i]) diff++;
            ap->release();
            memLinear = diff == 0 ? 1 : 0;
            SYSLOG("glkdiag", "aperture vs physique : %lu mots differents sur %lu -> %s", diff, n,
                   diff == 0 ? "PAS de fence : memoire telle que lue (lineaire si l'image est propre)" : "fence active : memoire tuilee");
        }
        writeFile("shotphys.bin", t, buf, bytes + 64);
        IOFree(buf, bytes + 64);
    }
    map->release();
    md->release();
}

// 1.7 (fb14b) : -glkfbcycle. À partir de 30 s après le chargement du FB, fait défiler en direct des variantes du plan 1A
// (tiling, ordre RGB) pendant 6 s chacune, deux fois. Un flash noir d'environ 0,3 s marque chaque changement d'étape.
// Le pas mémoire (pitch en octets) est conservé ; seul le registre STRIDE est recalculé selon l'unité du tiling.
// À la fin, on remet la config d'origine. Chaque étape est tracée (numéro, heure, valeurs écrites).
bool cycleWanted {false};
int cycleLastStep {-1};
bool cycleDone {false};
uint32_t cycleBaseCtl {0}, cyclePitch {0};
struct CycleVar { const char *name; int tiling; bool rgbx; };  // tiling -1 = configuration d'origine
const CycleVar cycleVars[] {
    {"0 ORIGINE", -1, false}, {"1 X-tiled", 1, false}, {"2 Y-tiled", 4, false}, {"3 Yf-tiled", 5, false},
    {"4 lineaire", 0, false}, {"5 X-tiled RB inverses", 1, true}, {"6 Y-tiled RB inverses", 4, true},
    {"7 lineaire RB inverses", 0, true},
};
const unsigned cycleStart = 30, cycleLen = 6, cycleRounds = 2;

void planeWrite(uint32_t ctl, uint32_t stride) {
    regs[0x70180 / 4] = ctl;
    regs[0x70188 / 4] = stride;
    regs[0x7019C / 4] = rd(0x7019C);  // l'écriture de PLANE_SURF arme la mise à jour au prochain vblank
}

void cycleTick() {
    if (!cycleWanted || cycleDone || !regs) return;
    unsigned sec = msSinceStart() / 1000;
    if (sec < cycleStart) return;
    unsigned n = arrsize(cycleVars);
    unsigned step = (sec - cycleStart) / cycleLen;
    if (cycleLastStep < 0) {
        cycleBaseCtl = rd(0x70180);
        uint32_t st = rd(0x70188) & 0x3FF;
        unsigned t = (cycleBaseCtl >> 10) & 7;
        cyclePitch = st * (t == 0 ? 64 : (t == 1 ? 512 : 128));
        trace("CYCLE debut : PLANE_CTL %08x STRIDE %08x -> pitch %u o ; %u variantes x %u s x %u tours", cycleBaseCtl,
              rd(0x70188), cyclePitch, n, cycleLen, cycleRounds);
    }
    if (step >= n * cycleRounds) {
        planeWrite(cycleBaseCtl, cyclePitch / ((((cycleBaseCtl >> 10) & 7) == 0) ? 64 : ((((cycleBaseCtl >> 10) & 7) == 1) ? 512 : 128)));
        cycleDone = true;
        trace("CYCLE fin : configuration d'origine remise (PLANE_CTL %08x)", cycleBaseCtl);
        return;
    }
    const CycleVar &v = cycleVars[step % n];
    uint32_t ctl = cycleBaseCtl, stride;
    if (v.tiling >= 0) ctl = (ctl & ~(7U << 10)) | (static_cast<uint32_t>(v.tiling) << 10);
    if (v.rgbx) ctl ^= (1U << 20);
    unsigned tl = (ctl >> 10) & 7;
    stride = cyclePitch / (tl == 0 ? 64 : (tl == 1 ? 512 : 128));
    if (static_cast<int>(step) != cycleLastStep) {
        // flash noir de repère
        planeWrite(ctl & ~(1U << 31), stride);
        IOSleep(300);
        planeWrite(ctl, stride);
        cycleLastStep = static_cast<int>(step);
        trace("CYCLE etape %u (tour %u) : variante %s -> PLANE_CTL %08x STRIDE %u (t=%u s)", step, step / n + 1, v.name, ctl, stride, sec);
    } else if (rd(0x70180) != ctl || (rd(0x70188) & 0x3FF) != stride) {
        planeWrite(ctl, stride);  // le FB a réécrit le plan : on réimpose la variante de l'étape
    }
}

// Correctif expérimental : plan 1A en linéaire si la mémoire l'est. Rappelé chaque seconde.
void dbufKeep();
void fixTick(thread_call_param_t, thread_call_param_t) {
    dbufKeep();
    cycleTick();
    if (linearWanted && regs && memLinear == 1) {
        uint32_t ctl = rd(0x70180), stride = rd(0x70188);
        unsigned tiling = (ctl >> 10) & 7;
        if ((ctl >> 31) && tiling != 0) {
            unsigned unit = tiling == 1 ? 512 : 128;
            uint32_t pitch = (stride & 0x3FF) * unit;
            uint32_t nctl = ctl & ~(7U << 10);
            regs[0x70180 / 4] = nctl;
            regs[0x70188 / 4] = pitch / 64;
            regs[0x7019C / 4] = rd(0x7019C); // l'écriture de PLANE_SURF arme la mise à jour au prochain vblank
            fixCount++;
            SYSLOG("glkdiag", "lineaire #%u : PLANE_CTL %08x -> %08x, STRIDE %08x -> %u (pitch %u o)", fixCount, ctl, nctl, stride, pitch / 64, pitch);
        }
    }
    uint64_t dl;
    nanoseconds_to_absolutetime(NSEC_PER_SEC, &dl);
    thread_call_enter_delayed(fixCall, mach_absolute_time() + dl);
}

// --------- wrappers des fonctions du FB KBL ---------
mach_vm_address_t orgClientNotify {0}, orgSetPowerWell {0}, orgInitDE {0}, orgUninitDE {0};

uint64_t wClientNotify(void *that, int client, bool sleeping) {
    ensureMmio();
    char a[200], b[200];
    stateStr(a, sizeof(a));
    auto r = reinterpret_cast<uint64_t (*)(void *, int, bool)>(orgClientNotify)(that, client, sleeping);
    stateStr(b, sizeof(b));
    trace("clientNotify(client %d, %s)\n          avant : %s\n          apres : %s", client, sleeping ? "DORT" : "REVEIL", a, b);
    return r;
}

uint64_t wSetPowerWell(void *that, void *fb, bool on) {
    ensureMmio();
    char a[200], b[200];
    stateStr(a, sizeof(a));
    auto r = reinterpret_cast<uint64_t (*)(void *, void *, bool)>(orgSetPowerWell)(that, fb, on);
    stateStr(b, sizeof(b));
    trace("setPowerWellState(fb %p, %s)\n          avant : %s\n          apres : %s", fb, on ? "ON" : "OFF", a, b);
    return r;
}

uint64_t wInitDE(void *that) {
    ensureMmio();
    char a[200], b[200];
    stateStr(a, sizeof(a));
    auto r = reinterpret_cast<uint64_t (*)(void *)>(orgInitDE)(that);
    stateStr(b, sizeof(b));
    trace("initDisplayEngine()\n          avant : %s\n          apres : %s", a, b);
    return r;
}

// 1.7 : correctif DBUF propre. Sur GLK, uninitDisplayEngine() (chemin KBL) coupe DBUF_CTL (bit 31) alors que le pipe A
// continue de balayer : image en code-barres / noire (fb4-fb6, trace fb7). On le rallume juste après, dans le même appel.
// Désactivable par -glkfbnodbuffix (la boucle -glkfbdbuf reste disponible en secours).
bool dbufFixEnabled {true};
unsigned dbufFixCount {0};
uint64_t wUninitDE(void *that) {
    ensureMmio();
    char a[200], b[200];
    stateStr(a, sizeof(a));
    auto r = reinterpret_cast<uint64_t (*)(void *)>(orgUninitDE)(that);
    const char *fix = "";
    if (dbufFixEnabled && regs) {
        uint32_t v = rd(0x45008);
        if (!(v & (1U << 31))) {
            regs[0x45008 / 4] = v | (1U << 31);
            unsigned i = 0;
            while (i < 100 && !(rd(0x45008) & (1U << 30))) { IODelay(10); i++; }
            dbufFixCount++;
            fix = (rd(0x45008) & (1U << 30)) ? " [DBUF rallume par le correctif]" : " [DBUF rallume mais etat toujours OFF]";
        }
    }
    stateStr(b, sizeof(b));
    if (dbufFixCount <= 3 || *fix == 0)
        trace("uninitDisplayEngine()%s\n          avant : %s\n          apres : %s", fix, a, b);
    return r;
}

// --------- 1.6 : topologie vue par l'accélérateur KBL ---------
mach_vm_address_t orgGetGPUInfo {0}, orgInitHWCaps {0}, fnSafeForceWake {0};

void dumpTopo(void *acc, const char *when) {
    auto f = [&](uint32_t off) { return *reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(acc) + off); };
    trace("topo %s : EU(+fd4)=%u freqmax(+ff0)=%u freqmin(+ff4)=%u fNumSubSlices(+ff8)=%u EUparSS?(+100c)=%u flags(+1018)=%08x"
          " sliceCfg(+1130)=%u tranches(+1134)=%u platformID(+1208)=%08x",
          when, f(0xfd4), f(0xff0), f(0xff4), f(0xff8), f(0x100c), f(0x1018), f(0x1130), f(0x1134), f(0x1208));
    auto mmioBase = *reinterpret_cast<volatile uint8_t **>(static_cast<uint8_t *>(acc) + 0x10b0);
    if (!mmioBase || !fnSafeForceWake) { trace("topo %s : pas de MMIO accel (%p) ou de SafeForceWake", when, mmioBase); return; }
    auto fw = reinterpret_cast<uint64_t (*)(void *, bool, unsigned)>(fnSafeForceWake);
    fw(acc, true, 5);
    static const struct { const char *n; uint32_t o; } r[] {
        {"A260", 0xA260}, {"A264", 0xA264}, {"A268", 0xA268}, {"FUSE2 9120", 0x9120}, {"EU_DIS0 9134", 0x9134},
        {"EU_DIS1 9138", 0x9138}, {"EU_DIS2 913C", 0x913C}, {"MCR FDC", 0xFDC}, {"20D8", 0x20D8}, {"7004", 0x7004},
        {"E194", 0xE194}, {"RP_STATE_CAP 145998", 0x145998}, {"GT_SLICE? 9140", 0x9140},
    };
    char line[400]; size_t n = 0;
    for (auto &x : r) {
        uint32_t v = *reinterpret_cast<volatile uint32_t *>(mmioBase + x.o);
        int k = snprintf(line + n, sizeof(line) - n, "%s=%08x ", x.n, v);
        if (k > 0) n += static_cast<size_t>(k);
        if (n >= sizeof(line) - 1) break;
    }
    fw(acc, false, 5);
    trace("topo %s (sous forcewake) : %s", when, line);
}

// 1.7 : topologie. Le GLK UHD 600 a 1 tranche, 2 subslices de 6 EU (fb12 : FUSE2 0x9120 bits 23:20 = 0xC, EU_DIS 0x88/SS).
// Le pilote KBL (spoof 0x87C0) prend la ligne SKU1 de g_cSkuGlobals = GT2 : 3 subslices de 8 EU. La ligne SKU0 (GT1) donne
// 2 subslices de 6 EU. On force +0xfd0 (index SKU) à 0 juste avant que initHardwareCaps() ne copie la ligne.
// Désactivable par -glkfbnotopo.
bool topoFixEnabled {true};
mach_vm_address_t accMmioOf(void *acc) { return reinterpret_cast<mach_vm_address_t>(*reinterpret_cast<volatile uint8_t **>(static_cast<uint8_t *>(acc) + 0x10b0)); }

uint64_t wInitHWCaps(void *that) {
    auto sku = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(that) + 0xfd0);
    uint32_t before = *sku;
    if (topoFixEnabled && before != 0) *sku = 0;
    auto r = reinterpret_cast<uint64_t (*)(void *)>(orgInitHWCaps)(that);
    trace("initHardwareCaps() -> %s ; SKU %u -> %u%s", (r & 0xFF) ? "OK" : "ECHEC", before, *sku,
          topoFixEnabled ? " (correctif topologie GT1)" : " (correctif desactive)");
    return r;
}

// 1.7 : fréquences. getGPUInfo lit RP_STATE_CAP en MCHBAR (0x145998), qui vaut 0 sur GLK -> +0xff0 (max) = +0xff4 (min) = 0.
// Sur GLK (i915 : BXT_RP_STATE_CAP 0x138170) : RP0 = bits 23:16, RP1 = 15:8, RPn = 7:0, unités de 50/3 MHz.
uint64_t wGetGPUInfo(void *that) {
    auto r = reinterpret_cast<uint64_t (*)(void *)>(orgGetGPUInfo)(that);
    auto f = [&](uint32_t off) { return reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(that) + off); };
    auto mm = reinterpret_cast<volatile uint8_t *>(accMmioOf(that));
    if (topoFixEnabled && mm && *f(0xff0) == 0 && *f(0xff4) == 0) {
        uint32_t cap = *reinterpret_cast<volatile uint32_t *>(mm + 0x138170);
        uint32_t rp0 = (cap >> 16) & 0xFF, rpn = cap & 0xFF;
        // 1.7.1 : sur GEN9 LP, l'unité de BXT_RP_STATE_CAP est 50/3 MHz (i915 n'applique pas GEN9_FREQ_SCALER), pas 50 MHz.
        // fb14b : 0x2a2a0c06 donnait 2100/300 MHz au lieu de 700/100 MHz.
        if (rp0 && rpn && rp0 >= rpn) {
            *f(0xff0) = rp0 * 50 / 3;
            *f(0xff4) = rpn * 50 / 3;
        }
        trace("frequences GLK : BXT_RP_STATE_CAP 0x138170 = %08x -> max %u MHz, min %u MHz", cap, *f(0xff0), *f(0xff4));
    }
    dumpTopo(that, "apres getGPUInfo");
    return r;
}

// Correctif DBUF (-glkfbdbuf) : appelé par la boucle d'une seconde.
void dbufKeep() {
    if (!dbufWanted || !regs) return;
    uint32_t v = rd(0x45008);
    if (v & (1U << 31)) return;
    regs[0x45008 / 4] = v | (1U << 31);
    unsigned i = 0;
    while (i < 100 && !(rd(0x45008) & (1U << 30))) { IODelay(10); i++; }
    uint32_t w = rd(0x45008);
    dbufCount++;
    if (dbufCount <= 20 || (dbufCount % 60) == 0)
        trace("DBUF reallume #%u : %08x -> %08x (state %s apres %u x 10 us)", dbufCount, v, w, (w & (1U << 30)) ? "ON" : "toujours OFF", i);
}

void tick(thread_call_param_t, thread_call_param_t) {
    if (stepIdx >= arrsize(steps)) return;
    // Même verrou que le despejo manuel : une étape automatique ne croise pas un despejo à la demande.
    if (dumpLock) IOLockLock(dumpLock);
    auto &s = steps[stepIdx];
    unsigned t = s.t;
    // ensureMmioLocked : le verrou est déjà pris (pas de double prise).
    if (ensureMmioLocked()) {
        Text o;
        if (o.init(512 * 1024)) {
            o.add("glkdiag GLKFBPatch t=%us apres chargement du FB KBL\n", t);
            doPci(o);
            if (s.what & DLight) doLight(o, t);
            if (s.what & DFull) {
                doFull(o); doGtt(o); doFences(o);
                // 001 (R2) : les sections nouvelles (PSR, GAMA, AMOSTRA) ne sont écrites que si le verrou de
                // sérialisation a pu être alloué ; sinon elles ne sont pas activées du tout.
                if (dumpFeaturesOk) { doPsr(o); doGamma(o); doSample(o); }
            }
            if (s.what & DBlocks) doBlocks(o);
            writeFile("regs.txt", t, o.buf, o.len);
            o.free();
        }
        if (s.what & DIoreg) {
            Text r;
            if (r.init(2 * 1024 * 1024)) {
                serializeEntry(r, igpu, 0);
                writeFile("ioreg.txt", t, r.buf, r.len);
                r.free();
            }
        }
        if ((s.what & DShot) && shotEnabled) { doShot(t); doPhysShot(t); }
        if ((dbufWanted || cycleWanted) && !fixCall) {
            fixCall = thread_call_allocate(fixTick, nullptr);
            if (fixCall) { trace("boucle 1 s demarree (dbuf %s, cycle %s)", dbufWanted ? "oui" : "non", cycleWanted ? "oui" : "non"); fixTick(nullptr, nullptr); }
        }
        if (linearWanted && !fixCall && memLinear == 1) {
            fixCall = thread_call_allocate(fixTick, nullptr);
            if (fixCall) { SYSLOG("glkdiag", "correctif lineaire actif"); fixTick(nullptr, nullptr); }
        } else if (linearWanted && memLinear == 0 && (s.what & DShot)) {
            SYSLOG("glkdiag", "correctif lineaire NON applique : fence active (memoire tuilee)");
        }
    }
    {
        Text bm;
        if (bm.init(16 * 1024)) { bm.len = bmi2Report(bm.buf, bm.cap); writeFile("bmi2.txt", t, bm.buf, bm.len); bm.free(); }
    }
    trace("etape t=%u : %s", t, ({ static char st[200]; stateStr(st, sizeof(st)); st; }));
    flushTrace(t);
    stepIdx++;
    if (stepIdx < arrsize(steps)) {
        uint64_t dl;
        nanoseconds_to_absolutetime(static_cast<uint64_t>(steps[stepIdx].t) * NSEC_PER_SEC, &dl);
        thread_call_enter_delayed(call, t0 + dl);
    } else {
        SYSLOG("glkdiag", "fin du diagnostic");
    }
    if (dumpLock) IOLockUnlock(dumpLock);
}

} // namespace

// 2.2 : options correctives lues une fois, avec ou sans diagnostic.
static void glkFlagsInit() {
    static bool done {false};
    if (done) return;
    done = true;
    diagOn = checkKernelArgument("-glkfbdiag") && !checkKernelArgument("-glkfbnodiag");
    shotEnabled = !checkKernelArgument("-glkfbnoshot");
    linearWanted = checkKernelArgument("-glkfblinear");
    dbufFixEnabled = !checkKernelArgument("-glkfbnodbuffix");
    cycleWanted = checkKernelArgument("-glkfbcycle");
    preemptCmd = checkKernelArgument("-glkfbpreemptcmd");
    topoFixEnabled = !checkKernelArgument("-glkfbnotopo");
    dbufWanted = checkKernelArgument("-glkfbdbuf");
    SYSLOG("glkfb", "diagnostics %s (-glkfbdiag)", diagOn ? "ON" : "off");
}

void glkDiagStart() {
    glkFlagsInit();
    if (!diagOn) return;
    if (call) return;
    {
        clock_sec_t sec; clock_usec_t usec;
        clock_get_calendar_microtime(&sec, &usec);
        snprintf(bootStamp, sizeof(bootStamp), "%lu", static_cast<unsigned long>(sec));
    }
    // IOLock unique (alloué une fois) : sérialise le despejo manuel et les étapes automatiques.
    // 001 (R2) : si l'allocation échoue, aucune des nouvelles fonctions n'est activée (ni despejo manuel,
    // ni sysctl, ni sections PSR/GAMA/AMOSTRA des étapes automatiques) : le reste du diagnostic continue.
    if (!dumpLock) {
        dumpLock = IOLockAlloc();
        if (!dumpLock)
            SYSLOG("glkdiag", "IOLock du diagnostic : allocation impossible -> despejo manuel (sysctl debug.glkfb.dump) "
                              "et sections PSR/GAMA/AMOSTRA des étapes automatiques désactivés");
    }
    dumpFeaturesOk = (dumpLock != nullptr);
    if (dumpFeaturesOk) dumpSysctlInstall();   // 001 : sysctl debug.glkfb.dump (écriture : root seulement)
    traceBuf = static_cast<char *>(IOMalloc(traceCap));
    call = thread_call_allocate(tick, nullptr);
    if (!call) { SYSLOG("glkdiag", "thread_call_allocate echoue"); return; }
    t0 = mach_absolute_time();
    uint64_t dl;
    nanoseconds_to_absolutetime(static_cast<uint64_t>(steps[0].t) * NSEC_PER_SEC, &dl);
    thread_call_enter_delayed(call, t0 + dl);
    SYSLOG("glkdiag", "diagnostic programme (%lu etapes, capture %s, correctif lineaire %s)", arrsize(steps),
           shotEnabled ? "oui" : "non", linearWanted ? "demande" : "non");
    trace("glkdiag 1.7 demarre (boucle dbuf %s, correctif dbuf %s, topologie GT1 %s, lineaire %s, cycle plan %s)", dbufWanted ? "OUI" : "non",
          dbufFixEnabled ? "OUI" : "non", topoFixEnabled ? "OUI" : "non", linearWanted ? "OUI" : "non", cycleWanted ? "OUI" : "non");
}

// Appelé au chargement du FB KBL (après les patches) : route les fonctions tracées.
void glkDiagRoute(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
    glkFlagsInit();
    if (checkKernelArgument("-glkfbnodiag")) return;   // ancien mode minimal (essais seulement)
    KernelPatcher::RouteRequest reqs[] {
        {"__ZN31AppleIntelFramebufferController12clientNotifyE15IntelClientID_tb", wClientNotify, orgClientNotify},
        {"__ZN31AppleIntelFramebufferController17setPowerWellStateEP21AppleIntelFramebufferb", wSetPowerWell, orgSetPowerWell},
        {"__ZN31AppleIntelFramebufferController17initDisplayEngineEv", wInitDE, orgInitDE},
        {"__ZN31AppleIntelFramebufferController19uninitDisplayEngineEv", wUninitDE, orgUninitDE},
    };
    for (auto &r : reqs) {
        patcher.clearError();
        bool ok = patcher.routeMultipleLong(index, &r, 1, address, size);
        trace("route %s : %s (err %d)", r.symbol, ok ? "OK" : "ECHEC", static_cast<int>(patcher.getError()));
        if (!ok) SYSLOG("glkfb", "route %s ECHEC (err %d)", r.symbol, static_cast<int>(patcher.getError()));
    }
    patcher.clearError();
}

// 1.7.1 : préemption. fb14b : 6 blocages GPU sur 7 suivent un changement de contexte « PREEMPTED » ; les threads EU
// préemptés ne reprennent pas sur GLK (workarounds GLK de préemption absents de la table KBL, p. ex. 0xE194).
// Avant IntelAccelerator::start(), on met Development/EnablePreemption = 0 dans les propriétés de l'accélérateur.
// -glkfbpreempt pour garder la préemption.
mach_vm_address_t orgAccStart {0}, orgInitModeRegs {0};

// 1.7.2 : -glkfbpreemptcmd. Garde la préemption, mais seulement entre deux commandes, comme i915 sur GLK :
//   WaDisable3DMidCmdPreemption   : GEN8_CS_CHICKEN1 (0x2580) bit 0 (GEN9_PREEMPT_3D_OBJECT_LEVEL) = 0
//   WaDisableGPGPUMidCmdPreemption: GEN8_CS_CHICKEN1 bits 2:1 = GEN9_PREEMPT_GPGPU_COMMAND_LEVEL (1 << 2)
//   WaEnableSamplerGPGPUPreemptionSupport : GEN9_HALF_SLICE_CHICKEN7 (0xE194) bit 2 = 1
// Registres « masked » : bits 31:16 = masque d'écriture. Écrits juste après initModeRegisters() d'Apple.
uint64_t wInitModeRegs(void *that) {
    auto r = reinterpret_cast<uint64_t (*)(void *)>(orgInitModeRegs)(that);
    auto mm = reinterpret_cast<volatile uint8_t *>(accMmioOf(that));
    if (preemptCmd && mm && fnSafeForceWake) {
        auto fw = reinterpret_cast<uint64_t (*)(void *, bool, unsigned)>(fnSafeForceWake);
        fw(that, true, 5);
        uint32_t before = *reinterpret_cast<volatile uint32_t *>(mm + 0x2580);
        *reinterpret_cast<volatile uint32_t *>(mm + 0x2580) = 0x00070004;
        *reinterpret_cast<volatile uint32_t *>(mm + 0xE194) = 0x00040004;
        uint32_t after = *reinterpret_cast<volatile uint32_t *>(mm + 0x2580), hs7 = *reinterpret_cast<volatile uint32_t *>(mm + 0xE194);
        fw(that, false, 5);
        trace("initModeRegisters : CS_CHICKEN1 %08x -> %08x, HALF_SLICE_CHICKEN7 -> %08x (preemption niveau commande)", before, after, hs7);
    }
    return r;
}
// 2.0.2 : -glkfbnorc. fb20 : bureau accéléré sans blocage, mais fonds de fenêtres criblés de petits blocs (grille) -> compression de
// rendu suspecte. IntelAccelerator::populateAccelConfig (0x2b17d) lit AllowRenderCompression et AllowIOSurfaceRenderCompression
// (utilGetProperty, défaut 1) -> bits 18 et 19 de +0x1018. On les met à 0 au niveau racine ET dans Development, avant start ;
// la trace après start montre les bits 18/19 effectifs.
void setZeroKeys(OSDictionary *d, IOService *svc, const char *const *keys, size_t n) {
    auto zero = OSNumber::withNumber(0ULL, 32);
    if (!zero) return;
    for (size_t i = 0; i < n; i++) {
        if (d) d->setObject(keys[i], zero);
        if (svc) svc->setProperty(keys[i], zero);
    }
    zero->release();
}
bool wAccStart(IOService *that, IOService *provider) {
    static const char *const rcKeys[] {"AllowRenderCompression", "AllowIOSurfaceRenderCompression"};
    bool noRc = checkKernelArgument("-glkfbnorc");
    auto dev = OSDynamicCast(OSDictionary, that->getProperty("Development"));
    if (noRc) {
        auto copy = dev ? OSDictionary::withDictionary(dev) : nullptr;
        setZeroKeys(copy, that, rcKeys, arrsize(rcKeys));
        if (copy) { that->setProperty("Development", copy); copy->release(); }
        dev = OSDynamicCast(OSDictionary, that->getProperty("Development"));
        trace("accel start : compression de rendu desactivee (-glkfbnorc : AllowRenderCompression / AllowIOSurfaceRenderCompression = 0)");
    }
    if (dev && preemptCmd) {
        trace("accel start : preemption gardee (mode commande via initModeRegisters, -glkfbpreemptcmd)");
    } else if (dev) {
        auto copy = OSDictionary::withDictionary(dev);
        if (copy) {
            auto cur = OSDynamicCast(OSNumber, copy->getObject("EnablePreemption"));
            trace("accel start : Development/EnablePreemption = %llu", cur ? cur->unsigned64BitValue() : 999ULL);
            if (!checkKernelArgument("-glkfbpreempt")) {
                auto zero = OSNumber::withNumber(0ULL, 32);
                if (zero) { copy->setObject("EnablePreemption", zero); zero->release(); }
                that->setProperty("Development", copy);
                trace("accel start : EnablePreemption mis a 0 (preemption desactivee)");
            }
            copy->release();
        }
    } else {
        trace("accel start : pas de dictionnaire Development");
    }
    bool r = reinterpret_cast<bool (*)(IOService *, IOService *)>(orgAccStart)(that, provider);
    uint32_t flags = *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uint8_t *>(that) + 0x1018);
    trace("accel start -> %s ; flags(+1018)=%08x : RenderCompression(bit18)=%u IOSurfaceRenderCompression(bit19)=%u",
          r ? "OK" : "ECHEC", flags, (flags >> 18) & 1, (flags >> 19) & 1);
    // 2.0.4 : EU max/min pour R_PWR_CLK_STATE (+0xda8 / +0xdac) et valeur RPCS que recevront les contextes ; 0x20C8 courant.
    auto f32 = [&](uint32_t off) { return *reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uint8_t *>(that) + off); };
    uint32_t rpcs20c8 = 0xdeadbeef;
    if (!diagOn) return r;
    if (auto mm = reinterpret_cast<volatile uint8_t *>(accMmioOf(that))) {
        if (fnSafeForceWake) reinterpret_cast<uint64_t (*)(void *, bool, unsigned)>(fnSafeForceWake)(that, true, 5);
        rpcs20c8 = *reinterpret_cast<volatile uint32_t *>(mm + 0x20C8);
        if (fnSafeForceWake) reinterpret_cast<uint64_t (*)(void *, bool, unsigned)>(fnSafeForceWake)(that, false, 5);
    }
    trace("accel start : EU max(+da8)=%u min(+dac)=%u (-glkfbrpcs %s) ; R_PWR_CLK_STATE 0x20C8 actuel = %08x",
          f32(0xda8), f32(0xdac), checkKernelArgument("-glkfbrpcs") ? "oui" : "non", rpcs20c8);
    return r;
}

// 1.8 : table des workarounds. InitKblWaTable() remplit le _WA_TABLE (187 octets, champs de 1 bit en unités de 32 bits ;
// ordre tiré de la chaîne de type du pilote Metal, voir wa_layout32.json) que le noyau transmet ensuite aux pilotes Metal/GL
// (IGAccelDevice::get_wa_table). On le trace (hex), ainsi que 256 octets de la table SKU.
// -glkfbwa64 : GLK (GEN9 LP) n'a pas d'instructions entières 64 bits natives (IGC : hasNoInt64Inst pour BXT/GLK) ;
//   on efface WaIs64BInstrEnabled (bit 1113, posé par la version KBL : or 0x6000000 sur le mot 64 bits à +0x88)
//   et on pose WaDisallow64BitImmMov (bit 379).
// -glkfbwaa64 : pose aussi WaOCLDisableA64Messages (bit 131), plus risqué (adressage 64 bits).
mach_vm_address_t orgInitWa {0};
void hexTrace(const char *what, const uint8_t *p, size_t n) {
    if (!diagOn) return;
    char line[200];
    for (size_t off = 0; off < n; off += 32) {
        size_t k = 0;
        for (size_t i = off; i < n && i < off + 32 && k + 3 < sizeof(line); i++) k += static_cast<size_t>(snprintf(line + k, sizeof(line) - k, "%02x", p[i]));
        trace("%s +%03lx : %s", what, off, line);
    }
}
inline bool waGet(const uint8_t *t, unsigned bit) { return (t[bit / 8] >> (bit % 8)) & 1; }
inline void waSet(uint8_t *t, unsigned bit, bool v) { if (v) t[bit / 8] |= static_cast<uint8_t>(1u << (bit % 8)); else t[bit / 8] &= static_cast<uint8_t>(~(1u << (bit % 8))); }

uint64_t wInitWa(uint8_t *wa, unsigned a, unsigned short b, unsigned short c, uint8_t *sku) {
    auto r = reinterpret_cast<uint64_t (*)(uint8_t *, unsigned, unsigned short, unsigned short, uint8_t *)>(orgInitWa)(wa, a, b, c, sku);
    trace("InitKblWaTable(wa %p, %u, 0x%x, 0x%x, sku %p)", wa, a, b, c, sku);
    if (wa) hexTrace("WA_TABLE", wa, 187);
    if (sku) hexTrace("SKU_TABLE", sku, 256);
    // 2.0.6 : -glkfbnohash. mtlprobe (fb25) : TOUS les pixel shaders perdent exactement 50 % des blocs 8x4 (motif XOR), alors que
    // calcul, blit et buffers sont parfaits -> écritures du Pixel Back End (PBE). initModeRegisters (0x2959f), si le bit WA 1042
    // WaCompressedResourceSamplerPbeMediaNewHashMode est posé : 0x7014 |= bit 13 (GEN9_PBE_COMPRESSED_HASH_SELECTION), 0xE194 |= bit 8
    // (GEN9_SAMPLER_HASH_COMPRESSED_READ_ADDR), 0x4DDC |= MMCD_PCLA|MMCD_HOTSPOT_EN ; bit 1043 WaCompressedResourceDisplayNewHashMode :
    // 0x42080 |= 0x8000 (SKL_DE_COMPRESSED_HASH_MODE). i915 ne fait ces écritures que si HAS_LLC (jamais sur GLK). On efface les deux.
    if (wa && checkKernelArgument("-glkfbnohash")) {
        bool pbe = waGet(wa, 1042), de = waGet(wa, 1043);
        waSet(wa, 1042, false);
        waSet(wa, 1043, false);
        trace("WA GLK hash : WaCompressedResourceSamplerPbeMediaNewHashMode %u -> 0, WaCompressedResourceDisplayNewHashMode %u -> 0", pbe, de);
    }
    if (wa && checkKernelArgument("-glkfbwa64")) {
        bool i64 = waGet(wa, 1113), imm = waGet(wa, 379);
        waSet(wa, 1113, false);
        waSet(wa, 379, true);
        trace("WA GLK 64 bits : WaIs64BInstrEnabled %u -> 0, WaDisallow64BitImmMov %u -> 1", i64, imm);
        if (checkKernelArgument("-glkfbwaa64")) {
            bool a64 = waGet(wa, 131);
            waSet(wa, 131, true);
            trace("WA GLK A64 : WaOCLDisableA64Messages %u -> 1", a64);
        }
    }
    return r;
}

// 1.9 : IGAccelDevice::get_hw_caps(in, out, inSize, outSize*) copie 0x58 octets de l'accélérateur (+0xfc0..+0x1017) vers
// les pilotes utilisateur (Metal, GL). Le pilote Metal en déduit ses limites de calcul (MTLIGAccelDevice.hwCLCaps, 0x36bcb) :
//   hwCLCaps[0] = EU x 7 (threads max ; MEDIA_VFE_STATE « Maximum Number of Threads » = hwCLCaps[0] - 1),
//   hwCLCaps[1] = EU / fNumSubSlices, hwCLCaps[2] = hwCLCaps[1] x 7 (threads par subslice),
//   hwCLCaps[3] = round_down_pow2(hwCLCaps[1] x 56) (maxTotalThreadsPerThreadgroup).
// Le « x 7 » est en dur (KBL : 7 threads par EU). GLK (GEN9 LP, Mesa : num_thread_per_eu = 6) n'en a que 6 :
// 12 EU -> 72 threads réels, mais le pilote programme 84 (VFE 83). Hypothèse : cause du blocage du batch de calcul 0x4020e000.
// Champs (offset dans la sortie = accel+0xfc0+off) : 00 révision PCI, 04 octet PCI 0x1f, 08 PCI dword 2, 0c 0, 10 SKU,
//   14 EU, 18 ligne SKU w0, 1c/20/24/28 threads max VS/HS/DS/GS (KBL 336 ; Mesa GLK 2x6 : 56), 2c w6, 30 fréq max, 34 fréq min,
//   38 subslices, 3c tranches, 40 L3 Ko, 44 bancs L3, 48 w13, 4c EU/subslice, 50/54 ?
// -glkfbeu10 : dans la COPIE envoyée à l'espace utilisateur seulement, EU 12 -> 10, pour que EU x 7 = 70 <= 72 threads réels
//   (et 5 x 7 = 35 <= 36 par subslice). Le noyau garde 12.
// -glkfbcaps3d : threads max VS/HS/DS/GS 336 -> 56 (valeurs Mesa GLK 2x6), dans la copie seulement.
mach_vm_address_t orgGetHwCaps {0};
bool capsEu10 {false}, caps3d {false};
SInt32 hwCapsCalls {0};
int wGetHwCaps(void *that, void *in, uint8_t *out, uint64_t inSize, uint64_t *outSize) {
    int r = reinterpret_cast<int (*)(void *, void *, uint8_t *, uint64_t, uint64_t *)>(orgGetHwCaps)(that, in, out, inSize, outSize);
    SInt32 n = OSIncrementAtomic(&hwCapsCalls);
    char proc[32] {};
    proc_selfname(proc, sizeof(proc));
    if (r != 0 || !out) {
        if (n < 40) trace("get_hw_caps #%d (%s) -> 0x%x, pas de sortie", n, proc, r);
        return r;
    }
    auto u = reinterpret_cast<uint32_t *>(out);
    if (n < 2) {
        hexTrace("HWCAPS", out, 0x58);
        trace("HWCAPS decode : rev %u devid? %08x SKU %u EU %u (GLK 12) w0 %u VS/HS/DS/GS %u/%u/%u/%u (GLK 56) w6 %u freq %u/%u MHz"
              " subslices %u (GLK 2) tranches %u L3 %u Ko bancs %u w13 %u EU/SS %u (GLK 6) +50 %08x +54 %08x",
              u[0], u[2], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15], u[16], u[17], u[18], u[19],
              u[20], u[21]);
        if (u[14]) trace("HWCAPS -> Metal hwCLCaps (calcul du pilote) : threads %u (GLK reel %u), EU/SS %u, threads/SS %u (GLK reel %u)",
                         u[5] * 7, u[5] * 6, u[5] / u[14], (u[5] / u[14]) * 7, (u[5] / u[14]) * 6);
    }
    char mods[120] {}; size_t m = 0;
    if (capsEu10 && u[5] == 12) {
        u[5] = 10;
        m += static_cast<size_t>(snprintf(mods + m, sizeof(mods) - m, " EU 12->10"));
    }
    if (caps3d && m < sizeof(mods)) {
        for (int i = 7; i <= 10; i++) if (u[i] > 56) u[i] = 56;
        m += static_cast<size_t>(snprintf(mods + m, sizeof(mods) - m, " VS/HS/DS/GS ->56"));
    }
    if (n < 40) trace("get_hw_caps #%d (%s) : EU %u SS %u EU/SS %u%s", n, proc, u[5], u[14], u[19], m ? mods : "");
    return r;
}

// 2.0.3 : -glkfbsnoop. GLK n'a pas de LLC partagé CPU/GPU. IGMemoryManager::initCache (0x215a6) écrit les 8 entrées PPAT
// (GEN8_PRIVATE_PAT_LO/HI, 0x40E0/0x40E4) au format BDW/KBL : bits 1:0 type mémoire (3 = WB), 3:2 cache cible, 5:4 âge ; les bits 7:6
// viennent d'octets de pile NON initialisés (andb $-0x40). Sur CHV/BXT/GLK, seul le bit 6 (snoop du cache CPU) compte (i915 :
// chv_setup_private_ppat, utilisé pour GEN9 LP : WB -> snoop, le reste ignoré). Sans snoop, le GPU lit la mémoire sans voir les
// écritures CPU encore en cache -> blocs périmés. Après l'appel d'origine : bit 6 = 1 pour les entrées WB, 0 pour les autres ;
// bit 7 effacé. IGMemoryManager +0x10 = IntelAccelerator (MMIO à +0x10b0), sous SafeForceWake comme Apple.
mach_vm_address_t orgInitCache {0};
bool snoopFix {false};
uint64_t wInitCache(void *mm) {
    auto r = reinterpret_cast<uint64_t (*)(void *)>(orgInitCache)(mm);
    void *acc = *reinterpret_cast<void **>(static_cast<uint8_t *>(mm) + 0x10);
    auto mmio = acc ? *reinterpret_cast<volatile uint8_t **>(static_cast<uint8_t *>(acc) + 0x10b0) : nullptr;
    if (!mmio || !fnSafeForceWake) { trace("initCache : pas d'accel/MMIO (%p) ou de SafeForceWake", mmio); return r; }
    auto fw = reinterpret_cast<uint64_t (*)(void *, bool, unsigned)>(fnSafeForceWake);
    fw(acc, true, 5);
    auto lo = reinterpret_cast<volatile uint32_t *>(mmio + 0x40E0), hi = reinterpret_cast<volatile uint32_t *>(mmio + 0x40E4);
    uint32_t blo = *lo, bhi = *hi;
    if (snoopFix) {
        uint8_t e[8];
        for (int i = 0; i < 4; i++) { e[i] = static_cast<uint8_t>(blo >> (8 * i)); e[4 + i] = static_cast<uint8_t>(bhi >> (8 * i)); }
        for (auto &b : e) b = static_cast<uint8_t>((b & 0x3f) | (((b & 3) == 3) ? 0x40 : 0));
        uint32_t nlo = 0, nhi = 0;
        for (int i = 0; i < 4; i++) { nlo |= static_cast<uint32_t>(e[i]) << (8 * i); nhi |= static_cast<uint32_t>(e[4 + i]) << (8 * i); }
        *lo = nlo; *hi = nhi;
    }
    uint32_t alo = *lo, ahi = *hi;
    fw(acc, false, 5);
    trace("initCache : PPAT LO %08x HI %08x -> %08x %08x (%s)", blo, bhi, alo, ahi,
          snoopFix ? "snoop GLK sur les entrees WB" : "lecture seule, -glkfbnosnoop");
    // 2.1.1 : boots noirs fb26 du 2026-12-02 (12:41, 12:48) : entrée 0 WB sans snoop (0b, 8b) -> le CPU lit des copies périmées
    // de ce qu'écrit le GPU (état des contextes, fences) : « ring is empty and all finished » mais fences jamais signalées,
    // puis gpuRestart en boucle. Les boots bons avaient le bit 6 par hasard (pile non initialisée). On le dit en clair.
    auto noSnoop = [](uint32_t l, uint32_t h, char *list, size_t cap) {
        int n = 0; size_t p = 0;
        for (int i = 0; i < 8; i++) {
            uint8_t e = static_cast<uint8_t>((i < 4 ? l : h) >> (8 * (i & 3)));
            if ((e & 3) == 3 && !(e & 0x40)) {
                n++;
                if (p + 3 < cap) { list[p++] = ' '; list[p++] = static_cast<char>('0' + i); }
            }
        }
        list[p] = 0;
        return n;
    };
    char lb[24], la[24];
    int nb = noSnoop(blo, bhi, lb, sizeof lb), na = noSnoop(alo, ahi, la, sizeof la);
    trace("initCache : entrees WB sans snoop : avant %d [%s ] apres %d [%s ] -> %s", nb, lb, na, la,
          na ? "RISQUE : boot noir / fences perdues (enlever -glkfbnosnoop)" : "OK");
    return r;
}

// 1.6 : appelé au chargement de l'accélérateur KBL quand il est autorisé (-glkfbaccel).
// 2.1.2 : snoop PPAT par défaut (-glkfbnosnoop pour l'enlever, essais seulement). Sans lui, un boot sur deux environ part en
// écran noir (bits 7:6 du PPAT = pile non initialisée). Il reste actif avec -glkfbnodiag : on ne route alors que initCache.
void glkDiagRouteAccel(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
    glkFlagsInit();
    snoopFix = !checkKernelArgument("-glkfbnosnoop");
    if (checkKernelArgument("-glkfbnodiag")) {
        if (!snoopFix) return;
        patcher.clearError();
        fnSafeForceWake = patcher.solveSymbol<mach_vm_address_t>(index, "__ZN16IntelAccelerator13SafeForceWakeEbj", address, size);
        patcher.clearError();
        KernelPatcher::RouteRequest req {"__ZN15IGMemoryManager9initCacheEv", wInitCache, orgInitCache};
        bool ok = fnSafeForceWake && patcher.routeMultipleLong(index, &req, 1, address, size);
        SYSLOG("glkfb", "PPAT snoop (sans diag) : %s", ok ? "OK" : "ECHEC");
        patcher.clearError();
        return;
    }
    patcher.clearError();
    glkDiagStart();  // l'accel peut se charger avant le FB : initialise trace et horodatage
    fnSafeForceWake = patcher.solveSymbol<mach_vm_address_t>(index, "__ZN16IntelAccelerator13SafeForceWakeEbj", address, size);
    trace("SafeForceWake(bool,uint) : %s", fnSafeForceWake ? "trouve" : "INTROUVABLE");
    patcher.clearError();
    KernelPatcher::RouteRequest reqs[] {
        {"__ZN16IntelAccelerator10getGPUInfoEv", wGetGPUInfo, orgGetGPUInfo},
        {"__ZN16IntelAccelerator16initHardwareCapsEv", wInitHWCaps, orgInitHWCaps},
        {"__ZN16IntelAccelerator5startEP9IOService", wAccStart, orgAccStart},
        {"__ZN16IntelAccelerator17initModeRegistersEv", wInitModeRegs, orgInitModeRegs},
        {"__Z14InitKblWaTableP9_WA_TABLEjttP22_OSX_SKU_FEATURE_TABLE", wInitWa, orgInitWa},
        {"__ZN15IGMemoryManager9initCacheEv", wInitCache, orgInitCache},
        {"__ZN13IGAccelDevice11get_hw_capsEP16_IntelHwCapsInfoS1_yPy", wGetHwCaps, orgGetHwCaps},
    };
    trace("IGC famille GLK (-glkfbigc) : %s (onProcLoad = %d)",
          glkIgcStatus < 0 ? "non demande" : glkIgcStatus == 0 ? "patch utilisateur enregistre" : "ECHEC", glkIgcStatus);
    trace("PPAT : snoop GLK %s", snoopFix ? "oui (defaut)" : "NON (-glkfbnosnoop)");
    capsEu10 = checkKernelArgument("-glkfbeu10");
    caps3d = checkKernelArgument("-glkfbcaps3d");
    trace("hwCaps : -glkfbeu10 %s, -glkfbcaps3d %s", capsEu10 ? "oui" : "non", caps3d ? "oui" : "non");
    for (auto &r : reqs) {
        patcher.clearError();
        bool ok = patcher.routeMultipleLong(index, &r, 1, address, size);
        trace("route %s : %s (err %d)", r.symbol, ok ? "OK" : "ECHEC", static_cast<int>(patcher.getError()));
        if (!ok) SYSLOG("glkfb", "route %s ECHEC (err %d)", r.symbol, static_cast<int>(patcher.getError()));
    }
    patcher.clearError();
}
