// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "omc/omc1.h"
#include "omc/brawl_pplus0.h"

// One declaration for both sides of the shared library, so MSVC sees the same linkage
// at the definition (C2375 otherwise).
#ifdef _WIN32
#ifdef orca_mesh_EXPORTS
#define ORCA_MESH_API __declspec(dllexport)
#else
#define ORCA_MESH_API __declspec(dllimport)
#endif
#else
#define ORCA_MESH_API __attribute__((visibility("default")))
#endif

// Only pass common ABI types between two independently linked session builds.
struct OrcaGuest
{
  void* ctx;
  void (*frame)(void*, uint64_t, const void*, size_t);
  void (*close)(void*);
};
extern "C" ORCA_MESH_API OrcaGuest OrcaMesh(const omc_config_v4&, const omc_callbacks_v4&,
                                            const omc_drv_host_v4&, const omc_bpp0_l1&,
                                            const omc_bpp0_fighter*, void (*on_void)(void*));
