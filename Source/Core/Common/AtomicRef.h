// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

// Apple's clang 16, the newest for macOS 15.4 on an Intel Mac, has no std::atomic_ref.
#ifndef __cpp_lib_atomic_ref
namespace std
{
template <typename T>
class atomic_ref
{
public:
  static constexpr bool is_always_lock_free = __atomic_always_lock_free(sizeof(T), nullptr);

  explicit atomic_ref(T& value) : m_value(&value) {}
  T load(memory_order order = memory_order_seq_cst) const
  {
    return __atomic_load_n(m_value, static_cast<int>(order));
  }
  void store(T value, memory_order order = memory_order_seq_cst) const
  {
    __atomic_store_n(m_value, value, static_cast<int>(order));
  }
  T exchange(T value, memory_order order = memory_order_seq_cst) const
  {
    return __atomic_exchange_n(m_value, value, static_cast<int>(order));
  }
  T fetch_add(T value, memory_order order = memory_order_seq_cst) const
  {
    return __atomic_fetch_add(m_value, value, static_cast<int>(order));
  }

private:
  T* m_value;
};
}  // namespace std
#endif
