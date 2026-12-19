// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Only a re-run followed by another re-run may skip drawing. Restore the edits at the next
// boundary, before any snapshot is saved or loaded. Skipping drawing can change unrelated RAM
// and the emulated clock, so sessions that checksum all RAM must opt in explicitly.

#pragma once

#include <array>
#include <cstddef>
#include <initializer_list>
#include <optional>

#include "Common/CommonTypes.h"

namespace Core
{
class System;
}

namespace Rollback::RerunHide
{
// Guest memory as the hide reads and writes it: Dolphin's, or a test's buffer.
class Memory
{
public:
  virtual ~Memory() = default;
  // [address, address + size) is guest RAM.
  virtual bool Valid(u32 address, u32 size) const = 0;
  virtual u8 Read8(u32 address) const = 0;
  virtual u32 Read32(u32 address) const = 0;
  virtual void Write8(u32 address, u8 value) = 0;
};

// One byte per record, relative to the pointer read from guest RAM. Exactly one of clear_bits
// and write must be specified. The optional guards skip a write when the preceding byte is zero
// or any masked bit of the target byte is set. A preceding guard occupies the first byte of
// the record (stride >= 2), with the target immediately after it.
struct Field
{
  u32 offset;
  u32 stride = 1;
  u8 clear_bits = 0;
  std::optional<u8> write = std::nullopt;
  bool require_previous_nonzero = false;
  u8 skip_if_set = 0;
};

struct Run
{
  u32 count;
  std::initializer_list<Field> fields;
};

// Parse a module's static description once. Expand in record order so the hot path needs no
// allocation and the order of writes (and restores) is exactly the one the module declared.
class Description
{
public:
  static constexpr size_t MAX_EDITS = 64;
  static constexpr std::optional<Description> Parse(u32 root_pointer,
                                                    std::initializer_list<Run> runs);

private:
  friend class Hider;
  explicit constexpr Description(u32 root_pointer) : m_root_pointer(root_pointer) {}
  u32 m_root_pointer;
  std::array<Field, MAX_EDITS> m_edits{};
  size_t m_count = 0;
};

constexpr std::optional<Description> Description::Parse(u32 root_pointer,
                                                        std::initializer_list<Run> runs)
{
  if (!root_pointer || root_pointer > UINT32_MAX - 3 || !runs.size())
    return std::nullopt;
  Description result(root_pointer);
  for (const Run& run : runs)
  {
    if (!run.count || !run.fields.size() ||
        run.count > (MAX_EDITS - result.m_count) / run.fields.size())
      return std::nullopt;
    for (u32 i = 0; i < run.count; ++i)
    {
      for (Field field : run.fields)
      {
        if (!field.stride || (field.clear_bits != 0) == field.write.has_value() ||
            (field.require_previous_nonzero && (!field.offset || field.stride < 2)) ||
            field.offset + u64{field.stride} * run.count > UINT32_MAX)
          return std::nullopt;
        field.offset += i * field.stride;
        for (size_t j = 0; j < result.m_count; ++j)
        {
          if (result.m_edits[j].offset == field.offset)
            return std::nullopt;
        }
        result.m_edits[result.m_count++] = field;
      }
    }
  }
  return result;
}

// What one hidden pass cleared, to put back.
class Hider
{
public:
  // No description or invalid guest memory leaves the whole pass untouched.
  bool Hide(Memory& memory, const Description* description);
  // Puts back what Hide cleared, unless the game wrote that byte since.
  void Restore(Memory& memory);
  size_t Pending() const { return m_count; }
  u64 Passes() const { return m_passes; }

private:
  struct Cleared
  {
    u32 address = 0;
    u8 before = 0;
    u8 written = 0;
  };
  std::array<Cleared, Description::MAX_EDITS> m_cleared{};
  size_t m_count = 0;
  u64 m_passes = 0;
};

// The pass about to run is a rollback re-run and another re-run follows it, so its picture is
// never shown. Set by whatever drives the re-runs (Orca::Net's session through RingPort, omc's
// Live, the harness) before the boundary that starts that pass ends; CPU thread.
void SetRerunFollows(bool follows);
bool RerunFollows();

// On when the active module supplies a description unless YG_RERUN_HIDE=0.
bool Enabled();
// YG_RERUN_HIDE=1: also in sessions whose checksums cover all of RAM (Orca::Net), which a hidden
// pass changes; their two sides then report a desync, so only for measurements.
bool ForcedOn();

// Rollback::OnFrameBoundary: Restore first thing, before any save or load; Apply last, once the
// pass that runs next is known. Apply hides that pass if it is a re-run another re-run follows;
// true when it did.
void OnBoundaryStart(Core::System& system);
bool OnBoundaryEnd(Core::System& system, bool rerun);
u64 HiddenPasses();
// Whether the pass that ran last (the one the current boundary ends) was hidden.
bool LastPassHidden();
}  // namespace Rollback::RerunHide
