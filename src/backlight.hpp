#pragma once
#include <Headers/kern_patcher.hpp>
// 002 : correction du PWM de la lumière de fond (registres BXT_BLC_PWM_* du Gemini Lake).
// Lit les boot-args (glkfbpwm, -glkfbnopwm). À appeler une fois, au démarrage du plugin.
void glkBacklightInit();
// Route les deux fonctions du FB KBL concernées (WriteRegister32, hwGetCRTC).
// À appeler au chargement du framebuffer KBL, après les patches.
void glkBacklightRoute(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size);
