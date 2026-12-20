#pragma once
namespace SerialInterface
{
enum SIDevices { SIDEVICE_NONE, SIDEVICE_WIIU_ADAPTER, SIDEVICE_GC_CONTROLLER,
                 SIDEVICE_GBA, SIDEVICE_GC_KEYBOARD };
inline bool SIDevice_IsGCController(SIDevices d)
{
  return d == SIDEVICE_GC_CONTROLLER || d == SIDEVICE_WIIU_ADAPTER;
}
}
