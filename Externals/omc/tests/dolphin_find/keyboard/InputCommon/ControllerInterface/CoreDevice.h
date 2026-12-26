#pragma once
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using ControlState = double;
namespace ciface::Core
{
enum class DeviceRemoval { Remove, Keep };
struct DeviceQualifier
{
  std::string source;
  int id;
  std::string name;
};
struct Device
{
  struct Input
  {
    virtual ~Input() = default;
    virtual std::string GetName() const = 0;
    virtual bool IsMatchingName(std::string_view name) const { return GetName() == name; }
    virtual bool IsHidden() const { return false; }
    virtual bool IsDetectable() const { return true; }
    virtual ControlState GetState() const = 0;
  };
  virtual ~Device() { for (auto* input : inputs) delete input; }
  virtual std::string GetName() const = 0;
  virtual std::string GetSource() const = 0;
  virtual DeviceRemoval UpdateInput() { return DeviceRemoval::Keep; }
  virtual bool IsVirtualDevice() const { return false; }
  static constexpr int DEFAULT_DEVICE_SORT_PRIORITY = 100;
  virtual int GetSortPriority() const { return 0; }
  const std::vector<Input*>& Inputs() const { return inputs; }
  Input* FindInput(std::string_view name) const
  {
    for (auto* input : inputs)
      if (input->IsMatchingName(name))
        return input;
    return nullptr;
  }
protected:
  void AddInput(Input* input) { inputs.push_back(input); }
  void AddCombinedInput(std::string, const std::pair<std::string, std::string>&) {}
private:
  std::vector<Input*> inputs;
};
}  // namespace ciface::Core
