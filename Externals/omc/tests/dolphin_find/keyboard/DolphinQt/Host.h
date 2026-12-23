#pragma once
struct Host
{
  static Host* GetInstance() { static Host h; return &h; }
  void SetRenderHandle(void* handle)
  {
    render_to_main = config_render_to_main;
    if (surface != handle)
      surface = handle, ++surface_changes;
  }
  bool GetRenderFocus() const { return focused && render_to_main; }
  bool focused = true;
  bool config_render_to_main = true;
  bool render_to_main = true;
  void* surface = nullptr;
  int surface_changes = 0;
};
