// Exercise Dolphin's actual embedded device with both outcomes of native discovery.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitKeyboardDevice.h"
#include "check.h"

using OmcKitQt::detail::EmbedKeyboard;
using namespace ciface::Core;

struct Native final : Device
{
  struct Control final : Input
  {
    Control(std::string n, double v) : name(std::move(n)), value(v) {}
    std::string GetName() const override { return name; }
    ControlState GetState() const override { return value; }
    std::string name;
    double value;
  };
  Control* x = new Control("X", 0);
  Native()
  {
    AddInput(x);
    AddInput(new Control("Axis X-", -0.25));
  }
  std::string GetName() const override { return "Keyboard Mouse"; }
  std::string GetSource() const override { return "DInput"; }
  DeviceRemoval UpdateInput() override { ++updates; return DeviceRemoval::Keep; }
  int updates = 0;
};

struct Devices
{
  std::shared_ptr<Device> device;
  int changes = 0;
  bool IsInit() const { return true; }
  std::shared_ptr<Device> FindDevice(const DeviceQualifier& q)
  {
    CHECK(q.source == "DInput" && q.id == 0 && q.name == "Keyboard Mouse");
    return device;
  }
  void PlatformPopulateDevices(auto fn) { fn(); ++changes; }
  void RemoveDevice(auto matches)
  {
    CHECK(matches(device.get()));
    device.reset();
  }
  bool AddDevice(std::shared_ptr<Device> d)
  {
    CHECK(!device);
    device = std::move(d);
    return true;
  }
};

int main()
{
  for (bool registered : {false, true})
  {
    auto native = registered ? std::make_shared<Native>() : nullptr;
    Devices devices{native};
    std::weak_ptr<EmbedKeyboard> installed;
    OmcKitQt::detail::EnsureKeyboard(devices, installed);
    OmcKitQt::detail::EnsureKeyboard(devices, installed);
    CHECK(devices.changes == 1 && installed.lock() == devices.device);
    auto& device = *devices.device;
    CHECK(device.GetSource() == "DInput" && device.GetName() == "Keyboard Mouse");
    auto* a = device.FindInput("X");
    CHECK(a && !a->GetState());
    installed.lock()->keys_down.SetKey(0x2d, true, false);
    CHECK(device.UpdateInput() == DeviceRemoval::Keep && a->GetState() == 1);
    Host::GetInstance()->focused = false;
    CHECK(!a->GetState());
    installed.lock()->keys_down.Release();
    Host::GetInstance()->focused = true;
    CHECK(!a->GetState());
    if (native)
    {
      CHECK(native->updates == 1);
      CHECK(device.FindInput("Axis X-")->GetState() == -0.25);
      native->x->value = 1;
      CHECK(a->GetState() == 1);
      Host::GetInstance()->focused = false;
      CHECK(!a->GetState());
      Host::GetInstance()->focused = true;
      installed.lock()->keys_down.SetKey(0x2d, true, false);
      CHECK(a->GetState() == 1);
      installed.lock()->keys_down.SetKey(0x2d, false, false);
      native->x->value = 0;
      CHECK(!a->GetState());
    }
    devices.device.reset();
    CHECK(installed.expired());
    OmcKitQt::detail::EnsureKeyboard(devices, installed);
    CHECK(devices.changes == 2 && !installed.expired());
  }
}
