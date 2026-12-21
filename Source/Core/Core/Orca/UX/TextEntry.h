// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Typing into Orca's own overlay screens (UX/BrawlOnlineSignIn.h). DolphinNoGUI feeds ImGui no
// keyboard, so while a screen captures the keyboard each platform's window loop hands its key
// presses and typed text here instead of to the game, the shortcuts and Orca's own keys (Escape,
// F8, Shift+Tab). The screen drains them on the video thread and passes them to ImGui.
//
// The game never sees them: while Capturing() (PadCaptured, unless SetPadToGame), every pad reads
// neutral, whatever background input
// or ORCA_VIRTUAL_PAD_ONLY say. Core::UpdateInputGate closes the input gate for every Dolphin device,
// and the session's pad reads (the app's, UX/ControllerSource.h LocalPad, and Dolphin's own in
// Rollback's local pad) check Capturing() themselves, so the first frame is neutral too, before the
// gate next moves. The player's controller reaches the screen as keys instead, whichever source
// the game reads it from (UX/DialogInput.h, through PressFromPad), and the mouse through Mouse and
// DialogInput::PointerOn.
// Host-only: nothing here reads or writes emulated state.
namespace Orca::UX::TextEntry
{
// The keys a screen acts on. Everything else typed arrives as text.
enum class Key
{
  NoKey,  // not one of these (X11 defines None)
  Tab,
  Enter,
  Escape,
  Backspace,
  Delete,
  Left,
  Right,
  Up,
  Down,
  Home,
  End,
};

struct Event
{
  Key key = Key::NoKey;  // NoKey: a text event
  bool shift = false;
  char32_t point = 0;  // the typed character, for a text event
  bool pad = false;    // from a pad's press (PressFromPad), not a keyboard
  bool pad_released = false;  // that pad let go of every button since the screen opened
  bool outside = false;       // Escape from a click outside the panel (PressOutside)
};

// Whether a screen holds the keyboard. Any thread; one atomic load.
bool Capturing();
// A screen that wants no pad (a waiting panel with only Cancel, which ignores pad presses): the
// app's pads reach the game while it holds the keyboard, so the player can answer the game's own
// questions under it (a first start's save file). The input gate stays open for them too
// (Core::UpdateInputGate). Cleared by SetCapturing. Any thread.
void SetPadToGame(bool pad_to_game);
// Whether the app's pads read neutral and reach the screen as keys: Capturing() and not PadToGame.
bool PadCaptured();
// Whether a window loop hands a key event to the screen instead of the game, its shortcuts and
// Orca's keys: a press or typed text, only while `capturing`. A release always passes, so nothing
// stays held. Every platform loop decides through this.
constexpr bool Swallows(bool capturing, bool release)
{
  return capturing && !release;
}
// The screen opened or closed. Closing drops anything not yet drained.
void SetCapturing(bool capturing);
// The open screen's focus is on one of its text fields: the keyboard's letters type into it, so
// none of them counts as a mapped GameCube A or B (UX/DialogInput.h StandardPad). Set by the
// screen as its focus moves; cleared whenever capture starts or ends. Any thread.
void SetTyping(bool typing);
bool Typing();

// Window loop: a key went down (repeats included; key-ups are not needed). The loop sends no text
// for a press with Ctrl, or Cmd on macOS, held. Ignored unless Capturing().
void Press(Key key, bool shift);
// A pad's press turned into a key (UX/PadKeys.h): the same as Press, except that it does not count
// as a keyboard for KeyboardSeen.
// `released`: PadKeys::Step::released.
void PressFromPad(Key key, bool released = true);
// Whether a keyboard pressed a key or typed text into a screen since the program started (Press,
// Type, TypeUtf16, and the app's key and text lines). A screen names keyboard keys only then: under
// the app, Orca's window never holds the keyboard, and the app forwards it only once it supports
// that. Any thread.
bool KeyboardSeen();
// Tests: forget that a keyboard was seen.
void ForgetKeyboardForTest();

// The mouse on a screen. DolphinNoGUI feeds the overlay's ImGui no mouse either, so while a screen
// captures, each platform's window loop hands it the pointer here; the screen hit-tests its own
// buttons and ImGui its fields. Positions are the window's client pixels, which are the overlay's.
//
// Window loop, on every poll or mouse message: the pointer at (x, y), or (-1, -1) outside the
// window, and the buttons held (bit 0 left, 1 right, 2 middle). Passed on only while Capturing();
// once capturing ends, one release at (-1, -1) is passed so no button stays held.
void Mouse(float x, float y, unsigned buttons);
// Window loop: a mouse button went down or up in Orca's window. Logs which button and which way,
// never where, whatever is open (a click that reached Orca shows in its log).
void LogMouseButton(int button, bool down);
// Video thread: the open screen's panel, in the overlay's pixels; cleared when capturing ends.
void SetFormRect(float x0, float y0, float x1, float y1);
// Whether (x, y) lies on the open screen's panel. macOS takes clicks there instead of letting them
// through to the app's page. Any thread.
bool OverForm(float x, float y);
// Window loop: a left press at (x, y) on the picture while the page's menu is open
// (InputCommon/MenuClick.h). Off the open screen's panel it queues an Escape event marked
// `outside`: the join panel's Ask page and lobby wait close as on Escape; every other reader
// ignores it (the join panel's search and hosted game, the Brawl Online sign-in, opt-in and chat,
// whose Escape would cancel something). Nothing with no screen open, on its panel, or before it has
// a panel (SetFormRect). Returns whether an Escape was queued. Any thread.
bool PressOutside(float x, float y);
// Tests: where Mouse sends what it passes on (nullptr: the overlay).
void SetMouseSinkForTest(void (*sink)(float x, float y, unsigned buttons));
// Window loop: typed text, UTF-8. Control characters, invalid UTF-8 and macOS's function-key
// characters (U+F700-U+F8FF) are dropped. Ignored unless Capturing().
void Type(std::string_view utf8);
// Windows' WM_CHAR, one UTF-16 unit at a time (a surrogate pair arrives as two).
void TypeUtf16(unsigned unit);

// Under the desktop app Orca's window never holds the keyboard (the app's window does), so the
// app forwards what is typed in its window while a screen captures. Orca prints TEXT_ON when a
// screen takes the keyboard and TEXT_OFF when it lets go (SetCapturing); in between the app sends
// its embed lines (DolphinNoGUI/Embed.h), never logged on either side:
//   text <hex>          typed text (a paste included): the UTF-8 bytes as lowercase hex
//   key <name>[ shift]  tab, enter, escape, backspace, delete, left, right, up, down, home, end
inline constexpr std::string_view TEXT_ON = "orca text on";
inline constexpr std::string_view TEXT_OFF = "orca text off";
// Outside an Orca session Status::Line is silent. Install Embed::Out after "ready" and
// announce any capture already taken during boot. nullptr restores session output.
void SetAppWriter(void (*writer)(const std::string&));
// The longest text line taken, in decoded bytes; a longer one is dropped whole.
inline constexpr std::size_t MAX_APP_TEXT = 1024;
// The stdin reader's thread: whether `line` is one of those two (then the caller wipes it and
// passes it on to nothing). Acted on only while Capturing(); malformed ones are dropped.
bool AppLine(std::string_view line);

// The keys each platform's window loop reports, from its own key codes.
Key KeyFromWin32(unsigned virtual_key);
Key KeyFromMac(unsigned key_code);
Key KeyFromX11(unsigned long keysym);

enum class Batch
{
  All,
  // One run of text or one key. Let ImGui consume an edit before moving to another field.
  FormEdit,
};

// What Drain hands over. Typed characters are as secret as the password they spell, so the batch
// zeroes its whole buffer when it goes out of scope, on every path out of the loop that reads it.
class Drained
{
public:
  Drained() = default;
  Drained(Drained&& other) noexcept : m_events(std::move(other.m_events)) {}
  Drained(const Drained&) = delete;
  Drained& operator=(const Drained&) = delete;
  Drained& operator=(Drained&&) = delete;
  ~Drained();

  std::vector<Event>::const_iterator begin() const { return m_events.begin(); }
  std::vector<Event>::const_iterator end() const { return m_events.end(); }
  bool empty() const { return m_events.empty(); }
  std::size_t size() const { return m_events.size(); }
  const Event& operator[](std::size_t i) const { return m_events[i]; }

private:
  friend Drained Drain(Batch);
  std::vector<Event> m_events;
};

// Video thread: queued presses and text, oldest first. Closing wipes any remaining edits.
Drained Drain(Batch batch = Batch::All);

// Video thread, inside an ImGui frame: passes an editing key or a character to ImGui's focused
// text field. Tab, Enter, Escape, Up and Down are the screen's own and are not passed.
void FeedImGui(const Event& event);

// Overwrites `size` bytes at `data` with zeros through a volatile pointer, so the compiler keeps the
// stores even when the memory is about to be freed. Plain C++: the same on every OS.
inline void WipeBytes(void* data, std::size_t size)
{
  volatile unsigned char* bytes = static_cast<volatile unsigned char*>(data);
  for (std::size_t i = 0; i < size; ++i)
    bytes[i] = 0;
}

// One line of text in a fixed buffer: ImGui InputText edits it in place, and Wipe zeroes it.
template <std::size_t N>
struct Field
{
  static_assert(N > 1);
  char text[N] = {};
  std::string_view View() const { return {text, Length()}; }
  std::size_t Length() const
  {
    std::size_t n = 0;
    while (n < N && text[n] != '\0')
      ++n;
    return n;
  }
  void Set(std::string_view value)
  {
    Wipe();
    const std::size_t n = value.size() < N - 1 ? value.size() : N - 1;
    for (std::size_t i = 0; i < n; ++i)
      text[i] = value[i];
  }
  void Wipe() { WipeBytes(text, N); }
};

// Video thread, inside an ImGui window: an ImGui InputText over [x, x + width] at `y`, `height`
// tall. `password` masks it. `focus` asks for the keyboard this frame (pass it on the frame the
// field becomes the focused one). Returns whether ImGui holds the field active afterwards.
bool Input(const char* id, char* text, std::size_t size, float x, float y, float width,
           float height, bool password, bool focus);

// Video thread, with an ImGui context: zeroes ImGui's own copies of what was typed into the fields
// Input drew (the active edit buffer, its revert copy, the undo record, the last deactivated
// field's text, and typed characters ImGui has queued but not used) and ends any edit in them, so
// the next frame reads the fields' own buffers again.
void ForgetImGuiText();
}  // namespace Orca::UX::TextEntry
