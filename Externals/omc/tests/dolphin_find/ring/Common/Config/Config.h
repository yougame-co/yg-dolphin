#pragma once
#include <optional>
#include "Core/HW/SI/SI_Device.h"
namespace Config
{
enum class LayerType { Base, CurrentRun };
struct Info { int port; int GetLocation() const { return port; } };
inline Info GetInfoForSIDevice(int port) { return {port}; }
inline std::optional<SerialInterface::SIDevices> devices[4];
inline auto& current = devices[1];
inline LayerType GetActiveLayerForConfig(Info i) { return devices[i.port] ? LayerType::CurrentRun : LayerType::Base; }
struct Layer
{
  template<class T> std::optional<T> Get(int port) { return devices[port]; }
};
inline Layer* GetLayer(LayerType) { static Layer l; return &l; }
inline auto Get(Info i) { return devices[i.port].value_or(SerialInterface::SIDEVICE_WIIU_ADAPTER); }
inline void SetCurrent(Info i, SerialInterface::SIDevices device) { devices[i.port] = device; }
inline void DeleteKey(LayerType, Info i) { devices[i.port].reset(); }
}
