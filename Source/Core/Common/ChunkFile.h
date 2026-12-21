// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Extremely simple serialization framework.

// (mis)-features:
// + Super fast
// + Very simple
// + Same code is used for serialization and deserializaition (in most cases)
// - Zero backwards/forwards compatibility
// - Serialization code for anything complex has to be manually written.

#include <array>
#include <cstddef>
#include <cstring>
#include <deque>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/Assert.h"
#include "Common/CommonTypes.h"
#include "Common/EnumMap.h"
#include "Common/Flag.h"
#include "Common/Inline.h"
#include "Common/JoinLayout.h"

// Wrapper class
class PointerWrap
{
public:
  enum class Mode
  {
    Read,
    Write,
    Measure,
    Verify,
  };

private:
  u8** m_ptr_current;
  u8* m_ptr_end;
  Mode m_mode;
  u8* m_start;
  Common::JoinLayout* m_layout = nullptr;
  u32 m_next_span = 0;
  bool m_network = false;
  size_t m_bytes = 32u << 20;
  size_t m_elements = 4u << 20;

  bool Charge(size_t count, size_t allocation, size_t minimum)
  {
    if (!m_network)
      return true;
    if (!IsReadMode() || count > m_elements || count > m_bytes / allocation ||
        count > static_cast<size_t>(m_ptr_end - *m_ptr_current) / minimum)
    {
      SetMeasureMode();
      return false;
    }
    m_elements -= count;
    m_bytes -= count * allocation;
    return true;
  }

public:
  PointerWrap(u8** ptr, size_t size, Mode mode)
      : m_ptr_current(ptr), m_ptr_end(*ptr + size), m_mode(mode), m_start(*ptr)
  {
  }

  void TrackJoin(Common::JoinLayout* layout) { m_layout = layout; }
  void NetworkRead(Common::JoinLayout* layout = nullptr)
  {
    m_network = true;
    m_layout = layout;
  }
  bool Network() const { return m_network; }
  Common::JoinLayout* Layout() const { return m_layout; }
  u32 Position() const { return static_cast<u32>(*m_ptr_current - m_start); }
  bool Complete() const
  {
    return IsReadMode() && *m_ptr_current == m_ptr_end &&
           (!m_layout || m_next_span == m_layout->count);
  }
  void RequireLocal(bool allowed)
  {
    if (!allowed && m_layout)
      m_layout->safe = false;
    if (!allowed && Network())
      SetMeasureMode();
  }
  bool ExpectJoin(Common::JoinField field) const
  {
    return IsReadMode() && m_layout && m_next_span < m_layout->count &&
           m_next_span < m_layout->spans.size() && m_layout->spans[m_next_span].field == field &&
           m_layout->spans[m_next_span].offset == Position();
  }
  void SkipInactive()
  {
    if (!ExpectJoin(Common::JoinField::Inactive))
      return SetMeasureMode();
    const auto size = m_layout->spans[m_next_span++].size;
    if (size > static_cast<size_t>(m_ptr_end - *m_ptr_current))
      return SetMeasureMode();
    *m_ptr_current += size;
  }
  void JoinRange(Common::JoinField field, u32 start)
  {
    if (!m_layout)
      return;
    const auto size = Position() - start;
    if (Network())
    {
      if (m_next_span >= m_layout->count || m_next_span >= m_layout->spans.size())
        return SetMeasureMode();
      const auto& span = m_layout->spans[m_next_span++];
      if (span.field != field || span.offset != start || span.size != size)
        SetMeasureMode();
    }
    else if (IsWriteMode() && m_layout->count < m_layout->spans.size())
      m_layout->spans[m_layout->count++] = {field, start, size};
    else
      m_layout->safe = false;
  }
  template <typename T>
  void DoSelector(T& value, bool allowed)
  {
    if (!m_layout && !Network())
      return Do(value);
    const auto old = value;
    const auto start = Position();
    Do(value);
    JoinRange(Common::JoinField::Selector, start);
    RequireLocal(allowed && old == value);
    if (Network())
      value = old;  // never dispatch a peer-selected factory, even after failure
  }

  void SetMeasureMode() { m_mode = Mode::Measure; }
  void SetVerifyMode() { m_mode = Mode::Verify; }
  bool IsReadMode() const { return m_mode == Mode::Read; }
  bool IsWriteMode() const { return m_mode == Mode::Write; }
  bool IsMeasureMode() const { return m_mode == Mode::Measure; }
  bool IsVerifyMode() const { return m_mode == Mode::Verify; }

  template <typename K, class V>
  void Do(std::map<K, V>& x)
  {
    u32 count = (u32)x.size();
    Do(count);
    if (!Charge(count, sizeof(std::pair<K, V>) + 64, 1))
      return;

    switch (m_mode)
    {
    case Mode::Read:
      for (x.clear(); count != 0; --count)
      {
        std::pair<K, V> pair;
        Do(pair.first);
        Do(pair.second);
        if (!IsReadMode())
          return;
        x.insert(std::move(pair));
      }
      break;

    case Mode::Write:
    case Mode::Measure:
    case Mode::Verify:
      for (auto& elem : x)
      {
        Do(elem.first);
        Do(elem.second);
      }
      break;
    }
  }

  template <typename V>
  void Do(std::set<V>& x)
  {
    u32 count = (u32)x.size();
    Do(count);
    if (!Charge(count, sizeof(V) + 64, 1))
      return;

    switch (m_mode)
    {
    case Mode::Read:
      for (x.clear(); count != 0; --count)
      {
        V value = {};
        Do(value);
        if (!IsReadMode())
          return;
        x.insert(std::move(value));
      }
      break;

    case Mode::Write:
    case Mode::Measure:
    case Mode::Verify:
      for (const V& val : x)
      {
        Do(val);
      }
      break;
    }
  }

  template <typename T>
  void Do(std::vector<T>& x)
  {
    DoContiguousContainer(x);
  }

  template <typename T>
  void Do(std::list<T>& x)
  {
    DoContainer(x);
  }

  template <typename T>
  void Do(std::deque<T>& x)
  {
    DoContainer(x);
  }

  template <typename T>
  void Do(std::basic_string<T>& x)
  {
    DoContiguousContainer(x);
  }

  template <typename T, typename U>
  void Do(std::pair<T, U>& x)
  {
    Do(x.first);
    Do(x.second);
  }

  template <typename T>
  void Do(std::optional<T>& x)
  {
    bool present = x.has_value();
    Do(present);

    switch (m_mode)
    {
    case Mode::Read:
      if (present)
      {
        x = std::make_optional<T>();
        Do(x.value());
      }
      else
      {
        x = std::nullopt;
      }
      break;

    case Mode::Write:
    case Mode::Measure:
    case Mode::Verify:
      if (present)
        Do(x.value());

      break;
    }
  }

  template <typename T, std::size_t N>
  void DoArray(std::array<T, N>& x)
  {
    DoArray(x.data(), static_cast<u32>(x.size()));
  }

  template <typename V, auto last_member, typename = decltype(last_member)>
  void DoArray(Common::EnumMap<V, last_member>& x)
  {
    DoArray(x.data(), static_cast<u32>(x.size()));
  }

  template <typename T>
  requires(std::is_trivially_copyable_v<T>)
  void DoArray(T* x, u32 count)
  {
    DoVoid(x, count * sizeof(T));
  }

  template <typename T>
  requires(!std::is_trivially_copyable_v<T>)
  void DoArray(T* x, u32 count)
  {
    for (u32 i = 0; i < count; ++i)
    {
      Do(x[i]);
      if (Network() && !IsReadMode())
        return;
    }
  }

  template <typename T, std::size_t N>
  void DoArray(T (&arr)[N])
  {
    DoArray(arr, static_cast<u32>(N));
  }

  // The caller is required to inspect the mode of this PointerWrap
  // and deal with the pointer returned from this function themself.
  [[nodiscard]] u8* DoExternal(u32& count)
  {
    Do(count);
    u8* current = *m_ptr_current;
    if (Network() && (!IsReadMode() || count > static_cast<size_t>(m_ptr_end - current)))
    {
      SetMeasureMode();
      return current;
    }
    *m_ptr_current += count;
    if (!IsMeasureMode() && *m_ptr_current > m_ptr_end)
    {
      // trying to read/write past the end of the buffer, prevent this
      SetMeasureMode();
    }
    return current;
  }

  // The reserved u32 is set to 0, and a pointer to it is returned.
  // The caller needs to fill in the reserved u32 with the appropriate value later on, if they
  // want a non-zero value there.
  [[nodiscard]] u8* ReserveU32()
  {
    u32 temp = 0;
    u8* previous_pointer = *m_ptr_current;
    Do(temp);
    return previous_pointer;
  }

  u32 GetOffsetFromPreviousPosition(u8* previous_pointer)
  {
    return static_cast<u32>((*m_ptr_current) - previous_pointer);
  }

  void Do(Common::Flag& flag)
  {
    bool s = flag.IsSet();
    Do(s);
    if (IsReadMode())
      flag.Set(s);
  }

  template <typename T>
  void Do(std::atomic<T>& atomic)
  {
    T temp = atomic.load(std::memory_order_relaxed);
    Do(temp);
    if (IsReadMode())
      atomic.store(temp, std::memory_order_relaxed);
  }

  template <typename T>
  requires(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
  void Do(T& x)
  {
    // Note:
    // Usually we can just use x = **ptr, etc.  However, this doesn't work
    // for unions containing BitFields (long story, stupid language rules)
    // or arrays.  This will get optimized anyway.
    DoVoid((void*)&x, sizeof(x));
  }

  void Do(bool& x)
  {
    // bool's size can vary depending on platform, which can
    // cause breakages. This treats all bools as if they were
    // 8 bits in size.
    u8 stable = static_cast<u8>(x);

    Do(stable);

    if (IsReadMode())
      x = stable != 0;
  }

  template <typename T>
  bool DoPointer(T*& x, T* const base, size_t count)
  {
    // pointers can be more than 2^31 apart, but you're using this function wrong if you need that
    // much range
    ptrdiff_t offset = x - base;
    Do(offset);
    if (IsReadMode())
    {
      if (offset < 0 || static_cast<size_t>(offset) > count)
      {
        SetMeasureMode();
        return false;
      }
      x = base + offset;
    }
    return true;
  }

  bool DoPointer(void*& x, void* const base, size_t count)
  {
    auto* ptr = static_cast<u8*>(x);
    if (!DoPointer(ptr, static_cast<u8*>(base), count))
      return false;
    x = ptr;
    return true;
  }

  // Rollback harness diagnostics: when set, DoMarker records (name, write position) in write mode.
  static inline std::vector<std::pair<std::string, const u8*>>* s_marker_log = nullptr;

  void DoMarker(const std::string& prevName, u32 arbitraryNumber = 0x42)
  {
    u32 cookie = arbitraryNumber;
    Do(cookie);
    if (s_marker_log && IsWriteMode())
      s_marker_log->emplace_back(prevName, *m_ptr_current);

    if (IsReadMode() && cookie != arbitraryNumber)
    {
      if (Network())
        return SetMeasureMode();
      PanicAlertFmtT(
          "Error: After \"{0}\", found {1} ({2:#x}) instead of save marker {3} ({4:#x}). Aborting "
          "savestate load...",
          prevName, cookie, cookie, arbitraryNumber, arbitraryNumber);
      SetMeasureMode();
    }
  }

  template <typename T, typename Functor>
  void DoEachElement(T& container, Functor member, u32 limit = ~0u)
  {
    u32 size = static_cast<u32>(container.size());
    Do(size);
    if ((Network() && size > limit) || !Charge(size, sizeof(typename T::value_type) + 48, 1))
      return SetMeasureMode();
    container.resize(size);

    for (auto& elem : container)
    {
      member(*this, elem);
      if (Network() && !IsReadMode())
        return;
    }
  }

private:
  template <typename T>
  void DoContiguousContainer(T& container)
  {
    u32 size = static_cast<u32>(container.size());
    Do(size);
    using Element = typename T::value_type;
    if (!Charge(size, sizeof(Element), std::is_trivially_copyable_v<Element> ? sizeof(Element) : 1))
      return;
    container.resize(size);

    if (size > 0)
      DoArray(&container[0], size);
  }

  template <typename T>
  void DoContainer(T& x)
  {
    DoEachElement(x, [](PointerWrap& p, typename T::value_type& elem) { p.Do(elem); });
  }

  DOLPHIN_FORCE_INLINE void DoVoid(void* data, size_t size)
  {
    if (Network() && (!IsReadMode() || size > static_cast<size_t>(m_ptr_end - *m_ptr_current)))
      return SetMeasureMode();
    if (!IsMeasureMode() && (*m_ptr_current + size) > m_ptr_end)
    {
      // trying to read/write past the end of the buffer, prevent this
      SetMeasureMode();
    }

    switch (m_mode)
    {
    case Mode::Read:
      memcpy(data, *m_ptr_current, size);
      break;

    case Mode::Write:
      memcpy(*m_ptr_current, data, size);
      break;

    case Mode::Measure:
      break;

    case Mode::Verify:
      DEBUG_ASSERT_MSG(COMMON, !memcmp(data, *m_ptr_current, size),
                       "Savestate verification failure: buf {} != {} (size {}).\n", fmt::ptr(data),
                       fmt::ptr(*m_ptr_current), size);
      break;
    }

    *m_ptr_current += size;
  }
};
