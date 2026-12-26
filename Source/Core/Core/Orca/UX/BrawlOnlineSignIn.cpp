// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/BrawlOnlineSignIn.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>
#include <picojson.h>

#ifdef ORCA_BO_LIVE
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
extern char** environ;
#endif
#endif

#include "Core/NetPlayProto.h"
#include "Core/Orca/BrawlOnlineAccount.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/UX/DialogInput.h"
#include "Core/Orca/UX/Kit.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/UX/TextEntry.h"

#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Core/Orca/Profile.h"
#ifdef ORCA_SIGNIN_PREVIEW
#include "Core/Orca/UX/Probe.h"
#endif

namespace Orca::UX::BrawlOnlineSignIn
{
namespace
{
namespace BO = Orca::BrawlOnline;
using Screen = BO::SignInFlow::Screen;
using TextEntry::Key;

constexpr std::string_view TITLE = "Sign in to Brawl Online";
constexpr const char* TEST_PANEL_ENV = "ORCA_TEST_BO_SIGNIN_PANEL";
#ifdef ORCA_BO_LIVE
constexpr std::string_view NOTE =
    "Your password goes only to Brawl Online's servers. YouGame remembers the link on this PC.";
constexpr std::string_view WORKING = "Talking to Brawl Online...";
constexpr std::string_view BROWSER =
    "Brawl Online's page is opening in your browser: press \"Forgot your password?\" there.";
#else
// A build without ORCA_BO_LIVE runs on the in-process stand-in (BrawlOnline::MakeTestTransport):
// the screen says so, and has no Forgot password? (no page of the service is in the program).
constexpr std::string_view NOTE = "Test build: nothing is sent to Brawl Online.";
constexpr std::string_view WORKING = "Working...";
#endif

// The keyboard's keys and the pad's (UX/PadKeys.h) do the same; the keys are named only once a
// keyboard reaches the screen.
constexpr std::string_view HINT_PAD = "A: choose · B: cancel · D-pad: move";
constexpr std::string_view HINT_KEYBOARD =
    "A or Enter: choose · B or Esc: cancel · D-pad, arrows or Tab: move";

// Sizes, in overlay units.
constexpr float PANEL_MAX_WIDTH = 76;
constexpr float PAD = 3;
constexpr float TITLE_SIZE = 5;
constexpr float TEXT_SIZE = 2.6f;
constexpr float FIELD_HEIGHT = 5.4f;
constexpr float BUTTON_SIZE = 3.0f;
constexpr float GAP = 1.4f;

enum class Item
{
  Email,
  Password,
  Name,
  Primary,   // Sign in, or Create account
  Switch,    // to the other form, or back to Sign in
  Forgot,
  Continue,  // after the email link was clicked
  Cancel,
};

bool IsField(Item item)
{
  return item == Item::Email || item == Item::Password || item == Item::Name;
}

std::vector<Item> ItemsOf(Screen screen)
{
  switch (screen)
  {
  case Screen::MakeAccount:
    return {Item::Email, Item::Password, Item::Name, Item::Primary, Item::Switch, Item::Cancel};
  case Screen::CheckEmail:
    return {Item::Continue, Item::Switch, Item::Cancel};
  default:
#ifdef ORCA_BO_LIVE
    return {Item::Email,  Item::Password, Item::Primary,
            Item::Switch, Item::Forgot,   Item::Cancel};
#else
    return {Item::Email, Item::Password, Item::Primary, Item::Switch, Item::Cancel};
#endif
  }
}

// Each item's row as Layout draws it: a field each, the main button alone, then the other buttons
// on one row when they fit side by side, else one each.
std::vector<int> RowsOf(const std::vector<Item>& items, bool buttons_in_row)
{
  std::vector<int> rows;
  int row = -1;
  bool in_shared_row = false;
  for (const Item item : items)
  {
    const bool shared = buttons_in_row && !IsField(item) && item != Item::Primary &&
                        item != Item::Continue;
    if (!(shared && in_shared_row))
      ++row;
    in_shared_row = shared;
    rows.push_back(row);
  }
  return rows;
}

std::string_view LabelOf(Item item, Screen screen)
{
  switch (item)
  {
  case Item::Email:
    return "Email";
  case Item::Password:
    return "Password";
  case Item::Name:
    return "Display name";
  case Item::Primary:
    return screen == Screen::MakeAccount ? "Create account" : "Sign in";
  case Item::Switch:
    return screen == Screen::SignIn      ? "Create account" :
           screen == Screen::MakeAccount ? "I have an account" :
                                           "Use another account";
  case Item::Forgot:
    return "Forgot password?";
  case Item::Continue:
    return "Continue";
  case Item::Cancel:
    return "Cancel";
  }
  return "";
}

// What the screen shows, copied from the flow after each call.
struct View
{
  Screen screen = Screen::SignIn;
  BO::Error error = BO::Error::None;
  std::string message;
  std::string server_message;
};

struct Session
{
  std::unique_ptr<BO::SignInFlow> flow;
  bool test_panel = false;
  Done done;
  // Set while a worker runs the flow. The video thread touches the flow only while it is clear.
  std::atomic<bool> busy = false;

  // The video thread's own, except that Close wipes the three fields from any thread. typed_lock
  // guards them: Draw holds it while it reads or edits them, and Close takes it to wipe them.
  std::mutex typed_lock;
  TextEntry::Field<256> email;
  TextEntry::Field<BO::PASSWORD_MAX * 4 + 1> password;
  TextEntry::Field<BO::DISPLAY_NAME_MAX * 4 + 1> name;
  Screen shown = Screen::SignIn;  // the screen `focus` indexes
  int focus = 0;
  bool focus_changed = true;
  bool edit_pending = false;
  // Whether the last layout drew the buttons after the main one side by side (else one per row).
  bool buttons_in_row = true;
  // The item a left click landed on in the last drawn frame, or -1.
  int clicked = -1;
  // The button the pointer moved onto in the last drawn frame, or -1 (DialogInput::PointerOn).
  int hovered = -1;
  std::string note;  // a line of the screen's own, after Forgot password?

  ~Session() { WipeTyped(); }

  // Holding typed_lock, or once no other thread can reach the session.
  void WipeTyped()
  {
    email.Wipe();
    password.Wipe();
    name.Wipe();
  }

  void Publish()
  {
    std::lock_guard lock(m_view_lock);
    m_view.screen = flow->CurrentScreen();
    m_view.error = flow->LastError();
    m_view.message = flow->Message();
    m_view.server_message = flow->ServerMessage();
  }
  View Snapshot()
  {
    std::lock_guard lock(m_view_lock);
    return m_view;
  }

private:
  std::mutex m_view_lock;
  View m_view;
};

std::mutex s_lock;
std::shared_ptr<Session> s_session;  // guarded by s_lock
// Screens closed off the video thread: its next Draw wipes what was typed into them and ImGui's
// copies (the video thread owns both). Guarded by s_lock.
std::vector<std::shared_ptr<Session>> s_closed;
bool (*s_online_check_for_test)() = nullptr;  // guarded by s_lock

std::shared_ptr<Session> Current()
{
  std::lock_guard lock(s_lock);
  return s_session;
}

// Video thread, holding session.typed_lock: wipes `session`'s fields and ImGui's copies of them.
void Forget(Session& session)
{
  session.WipeTyped();
  TextEntry::ForgetImGuiText();
}

// Closes `session` if it is still the open one. Video thread, holding session->typed_lock.
void CloseIf(const std::shared_ptr<Session>& session)
{
  {
    std::lock_guard lock(s_lock);
    if (s_session != session)
      return;
    s_session.reset();
  }
  // A call still in flight saves nothing now.
  session->flow->Cancel();
  TextEntry::SetCapturing(false);
  Forget(*session);
}

// Runs `job` on the flow on a thread of its own. The thread holds the session, so a screen closed
// meanwhile is freed when the call returns. Every call ends within the transport's timeout.
template <typename Job>
void Run(const std::shared_ptr<Session>& session, Job job)
{
  session->busy.store(true, std::memory_order_release);
  std::thread([session, job = std::move(job)]() mutable {
    job(*session->flow);
    session->Publish();
    session->busy.store(false, std::memory_order_release);
  }).detach();
}

#ifdef ORCA_BO_LIVE
// Opens Brawl Online's password page in the system browser. Only BrawlOnline::FORGOT_PASSWORD_URL
// (IsResetPageUrl): anything else is refused. The constant goes to the opener as one argument with
// no shell between.
void OpenInBrowser(std::string_view url)
{
  if (!BO::IsResetPageUrl(url))
    return;
  std::thread([target = std::string(BO::FORGOT_PASSWORD_URL)] {
#ifdef _WIN32
    const std::wstring wide(target.begin(), target.end());  // ASCII
    ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
#ifdef __APPLE__
    const char* program = "/usr/bin/open";
#else
    const char* program = "xdg-open";
#endif
    char* argv[] = {const_cast<char*>(program), const_cast<char*>(target.c_str()), nullptr};
    pid_t pid = 0;
    if (posix_spawnp(&pid, program, nullptr, nullptr, argv, environ) == 0)
      waitpid(pid, nullptr, 0);
#endif
  }).detach();
}
#endif

// The heap copy a worker wipes, so moving it between threads leaves no copy behind.
std::shared_ptr<std::string> Secret(std::string_view text)
{
  return std::make_shared<std::string>(text);
}

// Presses `item` on `screen`. Video thread, with no call in flight.
void Activate(const std::shared_ptr<Session>& s, Item item, Screen screen)
{
  switch (item)
  {
  case Item::Primary:
  {
#ifndef ORCA_BO_LIVE
    if (s->test_panel)
    {
      NOTICE_LOG_FMT(CORE, "test panel: submit pressed, fields filled: {} {}",
                     s->email.text[0] != '\0', s->password.text[0] != '\0');
      return;
    }
#endif
    s->note.clear();
    auto email = Secret(s->email.View());
    auto password = Secret(s->password.View());
    s->password.Wipe();
    // Ends ImGui's edit and zeroes its copies of the text (the edit buffer, undo, the last field's
    // text), so nothing of the password stays in ImGui or is written back into the field.
    TextEntry::ForgetImGuiText();
    ImGui::SetWindowFocus(nullptr);
    s->focus_changed = true;
    if (screen == Screen::MakeAccount)
    {
      auto name = std::make_shared<std::string>(s->name.View());
      Run(s, [email, password, name](BO::SignInFlow& flow) {
        flow.SubmitMakeAccount(*email, *password, *name);
        BO::Wipe(*email);
      });
    }
    else
    {
      Run(s, [email, password](BO::SignInFlow& flow) {
        flow.SubmitSignIn(*email, *password);
        BO::Wipe(*email);
      });
    }
    return;
  }
  case Item::Switch:
    s->note.clear();
    if (screen == Screen::SignIn)
      s->flow->ShowMakeAccount();
    else
      s->flow->ShowSignIn();
    s->Publish();
    return;
#ifdef ORCA_BO_LIVE
  case Item::Forgot:
    OpenInBrowser(BO::FORGOT_PASSWORD_URL);
    s->note = std::string(BROWSER);
    return;
#endif
  case Item::Continue:
    s->note.clear();
    Run(s, [](BO::SignInFlow& flow) { flow.Continue(); });
    return;
  case Item::Cancel:
    CloseIf(s);
    return;
  default:
    return;
  }
}

// The line under the form, and whether it reports a problem.
std::string StatusOf(const Session& s, const View& view, bool busy, bool* problem)
{
  *problem = false;
  if (busy)
    return std::string(WORKING);
  if (!s.note.empty())
    return s.note;
  const bool waiting = view.error == BO::Error::None || view.error == BO::Error::NeedsVerification ||
                       view.error == BO::Error::NotActivated;
  if (view.screen == Screen::CheckEmail && waiting)
    return BO::UserMessage(BO::Error::NeedsVerification);
  if (view.error == BO::Error::None)
    return {};
  *problem = true;
  return view.server_message.empty() ? view.message : view.server_message;
}

ImVec2 ButtonSize(float unit, std::string_view label)
{
  const ImVec2 text = Kit::Measure(Kit::LabelLook(unit, BUTTON_SIZE), label);
  return ImVec2(text.x + 2.8f * unit, text.y + 1.1f * unit);
}

// Lays the panel out from `top`, drawing it when `dl` is set. Returns its height.
float Layout(ImDrawList* dl, const std::shared_ptr<Session>& s, const View& view, bool busy,
             const std::vector<Item>& items, float unit, float centre_x, float top, float width)
{
  const float pad = PAD * unit;
  const float left = centre_x - width / 2 + pad;
  const float inner = width - 2 * pad;
  const ImU32 accent = Kit::Accent();
  const float alpha = busy ? 0.5f : 1.0f;
  float y = top + pad;

  // The title shrinks to the panel's inner width on a small display, never past its edges.
  float title_size = TITLE_SIZE;
  if (const float wide = Kit::Measure(Kit::TitleLook(unit, TITLE_SIZE), TITLE).x; wide > inner)
    title_size *= inner / wide;
  const Kit::TextLook title = Kit::TitleLook(unit, title_size);
  if (dl)
    Kit::Title(dl, ImVec2(centre_x, y), unit, TITLE, title_size, Kit::Align::Centre);
  y += Kit::Measure(title, TITLE).y + GAP * unit;

  const Kit::TextLook text = Kit::LabelLook(unit, TEXT_SIZE);
  const float line = Kit::Measure(text, "Ag").y;
  for (const std::string& part : Kit::Wrap(text, NOTE, inner))
  {
    if (dl)
      Kit::Label(dl, ImVec2(centre_x, y), unit, part, TEXT_SIZE, Kit::Align::Centre,
                 IM_COL32(235, 235, 240, 255));
    y += line;
  }
  y += GAP * unit;

  // The fields: a label, then the box ImGui's InputText edits.
  const float box_h = FIELD_HEIGHT * unit;
  const ImGuiStyle& style = ImGui::GetStyle();
  const float scale = std::max(0.01f, style.FontScaleMain * style.FontScaleDpi);
  for (std::size_t i = 0; i < items.size(); ++i)
  {
    const Item item = items[i];
    if (!IsField(item))
      continue;
    const bool focused = static_cast<int>(i) == s->focus;
    if (dl)
      Kit::Label(dl, ImVec2(left, y), unit, LabelOf(item, view.screen), TEXT_SIZE);
    y += line + 0.4f * unit;
    if (dl)
    {
      const ImVec2 min(left, y), max(left + inner, y + box_h);
      dl->AddRectFilled(min, max, IM_COL32(8, 10, 18, 235), 0.8f * unit);
      dl->AddRect(min, max, focused ? accent : IM_COL32(255, 255, 255, 90), 0.8f * unit, 0,
                  focused ? 0.35f * unit : 0.18f * unit);
      ImGui::PushFont(nullptr, box_h * 0.5f / scale);
      char* buffer = item == Item::Email    ? s->email.text :
                     item == Item::Password ? s->password.text :
                                              s->name.text;
      const std::size_t size = item == Item::Email    ? sizeof(s->email.text) :
                               item == Item::Password ? sizeof(s->password.text) :
                                                        sizeof(s->name.text);
      const char* id = item == Item::Email    ? "##bo-email" :
                       item == Item::Password ? "##bo-password" :
                                                "##bo-name";
      const bool active = TextEntry::Input(id, buffer, size, left, y, inner, box_h,
                                           item == Item::Password,
                                           focused && s->focus_changed && !busy);
      ImGui::PopFont();
      // A field takes the focus on a click only (DialogInput::PointerOn).
      if (DialogInput::PointerOn(min.x, min.y, max.x, max.y) == DialogInput::Pointer::Click)
        s->clicked = static_cast<int>(i);
      // The field lost the keyboard (a click elsewhere): ask again next frame.
      if (focused && !active && !busy)
        s->focus_changed = true;
      else if (focused)
        s->focus_changed = false;
    }
    y += box_h + GAP * unit;
  }

  // The status line: what's happening, or what went wrong in the server's words.
  bool problem = false;
  const std::string status = StatusOf(*s, view, busy, &problem);
  if (!status.empty())
  {
    for (const std::string& part : Kit::Wrap(text, status, inner))
    {
      if (dl)
        Kit::Label(dl, ImVec2(centre_x, y), unit, part, TEXT_SIZE, Kit::Align::Centre,
                   problem ? IM_COL32(255, 128, 112, 255) : IM_COL32_WHITE);
      y += line;
    }
    y += GAP * unit;
  }

  // The main button on a row of its own, then the rest, side by side when they fit. Every button
  // can be pressed, so none is grey (the overlay's look for inactive); the focused one is gold.
  const auto button = [&](std::size_t i, ImVec2 pos) {
    const Item item = items[i];
    const bool focused = static_cast<int>(i) == s->focus;
    const Kit::Tone tone = focused ? Kit::Tone::Gold : Kit::Tone::Blue;
    const Kit::Box box = Kit::LabelPlate(dl, pos, unit, LabelOf(item, view.screen), BUTTON_SIZE,
                                         Kit::Align::Left, tone, alpha);
    switch (DialogInput::PointerOn(box.min.x, box.min.y, box.max.x, box.max.y))
    {
    case DialogInput::Pointer::Click:
      s->clicked = static_cast<int>(i);
      break;
    case DialogInput::Pointer::Hover:
      s->hovered = static_cast<int>(i);
      break;
    case DialogInput::Pointer::None:
      break;
    }
    if (focused)
      dl->AddRect(ImVec2(box.min.x - 0.4f * unit, box.min.y - 0.4f * unit),
                  ImVec2(box.max.x + 0.4f * unit, box.max.y + 0.4f * unit), accent, unit, 0,
                  0.3f * unit);
  };
  std::vector<std::size_t> rest;
  for (std::size_t i = 0; i < items.size(); ++i)
  {
    const Item item = items[i];
    if (IsField(item))
      continue;
    if (item == Item::Primary || item == Item::Continue)
    {
      const ImVec2 size = ButtonSize(unit, LabelOf(item, view.screen));
      if (dl)
        button(i, ImVec2(centre_x - size.x / 2, y));
      y += size.y + GAP * unit;
    }
    else
    {
      rest.push_back(i);
    }
  }
  float row_w = 0, row_h = 0;
  for (const std::size_t i : rest)
  {
    const ImVec2 size = ButtonSize(unit, LabelOf(items[i], view.screen));
    row_w += size.x + (row_w > 0 ? GAP * unit : 0);
    row_h = std::max(row_h, size.y);
  }
  s->buttons_in_row = row_w <= inner;
  if (row_w <= inner)
  {
    float x = centre_x - row_w / 2;
    for (const std::size_t i : rest)
    {
      if (dl)
        button(i, ImVec2(x, y));
      x += ButtonSize(unit, LabelOf(items[i], view.screen)).x + GAP * unit;
    }
    y += row_h;
  }
  else
  {
    for (const std::size_t i : rest)
    {
      const ImVec2 size = ButtonSize(unit, LabelOf(items[i], view.screen));
      if (dl)
        button(i, ImVec2(centre_x - size.x / 2, y));
      y += size.y + 0.6f * unit;
    }
  }

  // How to use it, keyboard and pad.
  y += GAP * unit;
  for (const std::string& part : Kit::Wrap(text, Hint(TextEntry::KeyboardSeen()), inner))
  {
    if (dl)
      Kit::Label(dl, ImVec2(centre_x, y), unit, part, TEXT_SIZE, Kit::Align::Centre,
                 IM_COL32(200, 202, 212, 255));
    y += line;
  }
  return y + pad - top;
}
// Makes `flow` the open screen, replacing one already open. Nothing while online play runs.
std::shared_ptr<Session> Show(std::unique_ptr<BO::SignInFlow> flow, Done done,
                              bool test_panel = false)
{
  if (!flow || OnlineActive())
    return nullptr;
  auto session = std::make_shared<Session>();
  session->test_panel = test_panel;
  session->email.Set(flow->Email());
  session->name.Set(flow->DisplayName());
  session->flow = std::move(flow);
  session->done = std::move(done);
  session->Publish();
  {
    std::lock_guard lock(s_lock);
    if (s_session)
    {
      s_session->flow->Cancel();
      s_closed.push_back(std::move(s_session));
    }
    s_session = session;
  }
  TextEntry::SetCapturing(true);
  return session;
}

#ifdef ORCA_SIGNIN_PREVIEW
// Screenshots only, and only in a build configured with ORCA_SIGNIN_PREVIEW=ON (never a release:
// the package scripts and Tools/orca/bundle-key-guard.py refuse it). ORCA_BO_SIGNIN_PREVIEW=form,
// error or verify opens the screen at the first frame in that state, over canned answers made here
// in-process: nothing reaches the network, and no real account is involved.
constexpr const char* PREVIEW_ENV = "ORCA_BO_SIGNIN_PREVIEW";

class PreviewTransport final : public BO::Transport
{
public:
  explicit PreviewTransport(bool verify) : m_verify(verify) {}
  BO::HttpResult Post(const std::string& path, const std::string&, const std::string&) override
  {
    if (path != "/v1/auth/login")
      return {};
    if (!m_verify)
    {
      return {401, R"({"error":{"code":"bad_credentials","message":"Wrong email or password."}})"};
    }
    return {200, R"({"sessionToken":"preview-session","user":)" + Me() + "}"};
  }
  BO::HttpResult Get(const std::string& path, const std::string&) override
  {
    return path == "/v1/me" ? BO::HttpResult{200, Me()} : BO::HttpResult{};
  }

private:
  static std::string Me()
  {
    return R"({"uid":"00000000-0000-4000-8000-000000000000","email":"player@example.com",)"
           R"("emailVerified":false,"emailVerificationRequired":true,"displayName":"Player",)"
           R"("connectCode":null,"playKey":null,"latestVersion":"1.0","userJson":null})";
  }
  bool m_verify;
};

void OpenPreview()
{
  const std::string mode = Orca::GetEnv(PREVIEW_ENV);
  if (mode.empty() || !TestKnobsAllowed())
    return;
  if (mode != "form" && mode != "error" && mode != "verify")
  {
    WARN_LOG_FMT(CORE, "{}: '{}' is not form, error or verify", PREVIEW_ENV, mode);
    return;
  }
  // A folder of the preview's own per state, so a kept preview session never shows in another.
  const std::string dir = File::GetUserPath(D_CACHE_IDX) + "BrawlOnlinePreview/" + mode + "/";
  auto flow = BO::OpenSignIn("preview", "Player", std::make_unique<PreviewTransport>(mode == "verify"),
                             dir);
  const std::shared_ptr<Session> session = Show(std::move(flow), {});
  if (!session)
    return;
  if (mode == "form")
  {
    Run(session, [](BO::SignInFlow& f) { f.Start(); });
    return;
  }
  session->email.Set("player@example.com");
  Run(session, [](BO::SignInFlow& f) {
    f.Start();
    std::string password = "preview-password";
    f.SubmitSignIn("player@example.com", password);
  });
}
#endif
}  // namespace

std::string_view Note()
{
  return NOTE;
}

std::string_view Hint(bool keyboard)
{
  return keyboard ? HINT_KEYBOARD : HINT_PAD;
}

int MoveFocus(const std::vector<int>& row_of, int focus, Move move)
{
  const int n = static_cast<int>(row_of.size());
  if (n == 0)
    return 0;
  focus = std::clamp(focus, 0, n - 1);
  const int row = row_of[focus];
  switch (move)
  {
  case Move::Left:
    return focus > 0 && row_of[focus - 1] == row ? focus - 1 : focus;
  case Move::Right:
    return focus + 1 < n && row_of[focus + 1] == row ? focus + 1 : focus;
  case Move::Down:
  {
    for (int i = focus + 1; i < n; ++i)
    {
      if (row_of[i] != row)
        return i;
    }
    return 0;
  }
  case Move::Up:
  {
    // The first item of the row above, or of the last row from the top one.
    int i = focus;
    while (i > 0 && row_of[i - 1] == row)
      --i;
    const int above = i > 0 ? row_of[i - 1] : row_of[n - 1];
    int first = i > 0 ? i - 1 : n - 1;
    while (first > 0 && row_of[first - 1] == above)
      --first;
    return first;
  }
  }
  return focus;
}

bool OnlineActive()
{
  bool (*check)() = nullptr;
  {
    std::lock_guard lock(s_lock);
    check = s_online_check_for_test;
  }
  if (check)
    return check();
  // Not the room itself: under the desktop app this game always hosts one, alone until a friend
  // drops in. What counts is another player's game seeing this one's pads, now or about to.
  return Orca::Online::OthersPlaying() || NetPlay::IsNetPlayRunning();
}

void SetOnlineCheckForTest(bool (*check)())
{
  std::lock_guard lock(s_lock);
  s_online_check_for_test = check;
}

std::string Open(std::string_view player_id, std::string_view yougame_name, Done done)
{
  // Signed in on this PC already: no screen, the kept file.
  if (std::string path = BO::UserJsonPath(player_id); !path.empty())
    return path;
  if (OnlineActive())
    return {};
  OpenFlow(BO::OpenSignIn(player_id, yougame_name), std::move(done));
  return {};
}

#ifndef ORCA_BO_LIVE
namespace
{
// ORCA_TEST_BO_SIGNIN=<file>: an agent seat signing in at a stand-in's accounts server
// (BoMode.cpp StandInOnly; never a live build) fills the screen's fields from the file
// ({"tries":[{"email":..,"password":..},..]}, read here and never logged) and presses Sign in
// once per try, as a player typing them would, then Continue while the screen waits on the email
// link, logging what the screen shows after each press. On Done it finishes the screen the way
// Draw does, for a headless seat whose overlay never draws.
constexpr const char* DRIVE_ENV = "ORCA_TEST_BO_SIGNIN";

void LogView(const std::shared_ptr<Session>& s, std::string_view what)
{
  const View v = s->Snapshot();
  constexpr std::array<std::string_view, 4> NAMES{"sign in", "make account", "check email", "done"};
  NOTICE_LOG_FMT(CORE, "Sign-in test: {}: screen '{}', error {}, says '{}' (server '{}')", what,
                 NAMES[static_cast<size_t>(v.screen)], BO::ErrorName(v.error), v.message,
                 v.server_message);
}

void DriveForTest(std::shared_ptr<Session> s, std::string path)
{
  const auto idle = [&s] {
    for (int i = 0; i < 1200 && s->busy.load(std::memory_order_acquire); ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
  };
  std::string text;
  picojson::value v;
  const bool read = File::ReadFileToString(path, text) && picojson::parse(v, text).empty() &&
                    v.is<picojson::object>() && v.contains("tries") && v.get("tries").is<picojson::array>();
  BO::Wipe(text);
  if (!read)
  {
    NOTICE_LOG_FMT(CORE, "Sign-in test: {} is not {{\"tries\":[..]}}; leaving the screen alone", DRIVE_ENV);
    return;
  }
  idle();
  LogView(s, "opened");
  int n = 0;
  for (picojson::value& t : v.get("tries").get<picojson::array>())
  {
    ++n;
    if (Current() != s || s->Snapshot().screen != Screen::SignIn || !t.is<picojson::object>())
      break;
    auto email = Secret(t.contains("email") && t.get("email").is<std::string>() ? t.get("email").get<std::string>() : "");
    auto password = Secret(t.contains("password") && t.get("password").is<std::string>() ? t.get("password").get<std::string>() : "");
    {
      std::lock_guard typed(s->typed_lock);
      s->email.Set(*email);  // the password field stays empty, as Activate leaves it after Sign in
    }
    Run(s, [email, password](BO::SignInFlow& flow) {
      flow.SubmitSignIn(*email, *password);
      BO::Wipe(*email);
      BO::Wipe(*password);
    });
    idle();
    LogView(s, fmt::format("Sign in, try {}", n));
  }
  for (auto& t : v.get("tries").get<picojson::array>())
    if (t.is<picojson::object>())
      for (auto& [key, value] : t.get<picojson::object>())
        if (value.is<std::string>())
          BO::Wipe(value.get<std::string>());
  for (int i = 0; i < 24 && Current() == s && s->Snapshot().screen == Screen::CheckEmail; ++i)
  {
    std::this_thread::sleep_for(std::chrono::seconds(5));
    Run(s, [](BO::SignInFlow& flow) { flow.Continue(); });
    idle();
    LogView(s, fmt::format("Continue, press {}", i + 1));
  }
  std::unique_lock typed(s->typed_lock);
  {
    std::lock_guard lock(s_lock);
    if (s_session != s)
    {
      NOTICE_LOG_FMT(CORE, "Sign-in test: the screen closed itself");
      return;
    }
    if (s->Snapshot().screen != Screen::Done)
    {
      NOTICE_LOG_FMT(CORE, "Sign-in test: not signed in; the screen stays open");
      return;
    }
    s_session.reset();
  }
  const std::string user_json = s->flow->UserJsonPath();
  Done done = std::move(s->done);
  TextEntry::SetCapturing(false);
  s->WipeTyped();
  typed.unlock();
  NOTICE_LOG_FMT(CORE, "Sign-in test: signed in; the screen closes");
  if (done)
    done(user_json);
}
}  // namespace
#endif

bool OpenFlow(std::unique_ptr<BrawlOnline::SignInFlow> flow, Done done)
{
  const std::shared_ptr<Session> session = Show(std::move(flow), std::move(done));
  if (!session)
    return false;
  // A kept session goes straight to checking the email (SignInFlow::Start).
  Run(session, [](BO::SignInFlow& f) { f.Start(); });
#ifndef ORCA_BO_LIVE
  if (std::string drive = Orca::GetEnv(DRIVE_ENV); !drive.empty() && Orca::AgentSeat())
    std::thread(DriveForTest, session, std::move(drive)).detach();
#endif
  return true;
}

bool TestPanelEnabled()
{
  return !BO::LIVE && Orca::GetEnv(TEST_PANEL_ENV) == "1" && Orca::AgentSeat() &&
         !Orca::GetEnv("YOUGAME_TEST_LABEL").empty();
}

bool OpenTestPanelIfRequested()
{
  if (Orca::GetEnv(TEST_PANEL_ENV) != "1")
    return false;
#ifndef ORCA_BO_LIVE
  if (TestPanelEnabled())
  {
    // Only use the flow for local screen changes. Never look up a player, call Start,
    // run the file driver or submit to a transport. Store::For only constructs a path.
    auto store = BO::Store::For("test-panel", "./");
    if (store && Show(std::make_unique<BO::SignInFlow>(BO::MakeTestTransport(),
                                                       std::move(*store), "Player"), {}, true))
      NOTICE_LOG_FMT(CORE, "test panel: opened offline");
    else
      WARN_LOG_FMT(CORE, "test panel: refused to open sign-in");
    return true;  // Never fall through to a real identity lookup.
  }
#endif
  WARN_LOG_FMT(CORE, "{} refused: requires a non-live build and a labeled agent seat",
               TEST_PANEL_ENV);
  return false;
}

bool IsOpen()
{
  std::lock_guard lock(s_lock);
  return s_session != nullptr;
}

void Close()
{
  std::shared_ptr<Session> closed;
  {
    std::lock_guard lock(s_lock);
    if (s_session)
    {
      closed = s_session;
      closed->flow->Cancel();
      s_closed.push_back(std::move(s_session));
    }
  }
  TextEntry::SetCapturing(false);
  // Taken after s_lock is let go: Draw takes typed_lock first, then s_lock.
  if (closed)
  {
    std::lock_guard typed(closed->typed_lock);
    closed->WipeTyped();
  }
}

void Draw()
{
#ifdef ORCA_SIGNIN_PREVIEW
  static bool s_preview_checked = false;
  if (!s_preview_checked)
  {
    s_preview_checked = true;
    if (!TestPanelEnabled())
      OpenPreview();
  }
#endif
  std::vector<std::shared_ptr<Session>> closed;
  {
    std::lock_guard lock(s_lock);
    closed.swap(s_closed);
  }
  for (const std::shared_ptr<Session>& old : closed)
  {
    std::lock_guard typed(old->typed_lock);
    Forget(*old);
  }
  const std::shared_ptr<Session> s = Current();
  if (!s)
    return;
  std::unique_lock typed(s->typed_lock);
  // Online play started under the screen: close it at once. While it captures, the input gate is
  // closed and every pad reads neutral, which a match would send as this player's real input.
  if (OnlineActive())
  {
    CloseIf(s);
    return;
  }
  bool busy = s->busy.load(std::memory_order_acquire);
  View view = s->Snapshot();
  if (!busy && view.screen == Screen::Done)
  {
    const std::string path = s->flow->UserJsonPath();
    Done done = std::move(s->done);
    CloseIf(s);
    typed.unlock();
    if (done)
      done(path);
    return;
  }
  std::vector<Item> items = ItemsOf(view.screen);
  if (view.screen != s->shown)
  {
    s->shown = view.screen;
    s->focus = 0;
    s->focus_changed = true;
  }
  s->focus = std::clamp(s->focus, 0, static_cast<int>(items.size()) - 1);

  // FeedImGui queues input for the next frame. A single pipe read can contain both fields,
  // Tab and Enter. Keep each edit with its field and let InputText apply it before submitting.
  const auto batch = busy ? TextEntry::Batch::All : TextEntry::Batch::FormEdit;
  const auto events = std::exchange(s->edit_pending, false) ? TextEntry::Drained{} :
                                                            TextEntry::Drain(batch);
  for (const TextEntry::Event& event : events)
  {
    // A click outside the panel while the page's menu is open (TextEntry::PressOutside) closes
    // only the page's menu: Escape here would cancel a call in flight and drop what was typed.
    if (event.outside)
      continue;
    if (event.key == Key::Escape)
    {
      CloseIf(s);
      return;
    }
    if (busy)
      continue;
    const int n = static_cast<int>(items.size());
    const auto focus_on = [&](int to) {
      if (to != s->focus)
        s->focus_changed = true;
      s->focus = to;
    };
    const bool on_button = !IsField(items[s->focus]);
    if (event.key == Key::Tab)
    {
      focus_on((s->focus + (event.shift ? -1 : 1) + n) % n);
    }
    else if (event.key == Key::Down || event.key == Key::Up)
    {
      focus_on(MoveFocus(RowsOf(items, s->buttons_in_row), s->focus,
                         event.key == Key::Down ? Move::Down : Move::Up));
    }
    else if ((event.key == Key::Left || event.key == Key::Right) && on_button)
    {
      focus_on(MoveFocus(RowsOf(items, s->buttons_in_row), s->focus,
                         event.key == Key::Right ? Move::Right : Move::Left));
    }
    else if (event.key == Key::Enter)
    {
      const Item item = items[s->focus];
      // The rest of this frame's keys belonged to the screen that is about to be left.
      TextEntry::Drain();
      Activate(s, IsField(item) ? Item::Primary : item, view.screen);
      break;
    }
    else if (IsField(items[s->focus]))
    {
      TextEntry::FeedImGui(event);
      s->edit_pending = true;
    }
  }
  if (Current() != s)
    return;
  busy = s->busy.load(std::memory_order_acquire);
  view = s->Snapshot();
  items = ItemsOf(view.screen);
  if (view.screen != s->shown)
  {
    s->shown = view.screen;
    s->focus = 0;
    s->focus_changed = true;
  }
  s->focus = std::clamp(s->focus, 0, static_cast<int>(items.size()) - 1);
  // A field's letters are typed, never a mapped A or B (UX/DialogInput.h StandardPad).
  TextEntry::SetTyping(IsField(items[s->focus]));

  const ImVec2 display = ImGui::GetIO().DisplaySize;
  const float unit = OverlayUnit(display.y);
  if (unit <= 0 || !(display.x >= 1))
    return;
  const float width = std::min(display.x - 4 * unit, PANEL_MAX_WIDTH * unit);
  const float centre_x = display.x / 2;
  const float height = Layout(nullptr, s, view, busy, items, unit, centre_x, 0, width);
  const float top = std::max(0.0f, (display.y - height) / 2);

  // A button has the focus: no field keeps ImGui's keyboard.
  if (s->focus_changed && !IsField(items[s->focus]))
  {
    ImGui::SetWindowFocus(nullptr);
    s->focus_changed = false;
  }
  else if (s->focus_changed)
  {
    ImGui::SetNextWindowFocus();
  }
  ImGui::SetNextWindowPos(ImVec2(0, 0));
  ImGui::SetNextWindowSize(display);
  constexpr ImGuiWindowFlags FLAGS = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
                                     ImGuiWindowFlags_NoScrollWithMouse;
  if (ImGui::Begin("##orca-brawl-online-sign-in", nullptr, FLAGS))
  {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // The game dims behind the panel.
    dl->AddRectFilled(ImVec2(0, 0), display, IM_COL32(0, 0, 0, 150));
    Kit::Plate(dl, ImVec2(centre_x - width / 2, top), ImVec2(centre_x + width / 2, top + height),
               unit, Kit::Tone::Panel);
    s->clicked = -1;
    s->hovered = -1;
    Layout(dl, s, view, busy, items, unit, centre_x, top, width);
  }
  ImGui::End();
  TextEntry::SetFormRect(centre_x - width / 2, top, centre_x + width / 2, top + height);

  // A click (the window loop hands the overlay the mouse while the screen captures, TextEntry.h)
  // focuses a field, or presses a button as Enter on it would.
  const int clicked = std::exchange(s->clicked, -1);
  const int hovered = std::exchange(s->hovered, -1);
  const int n = static_cast<int>(items.size());
  if (busy)
    return;
  if (clicked >= 0 && clicked < n)
  {
    if (clicked != s->focus)
      s->focus_changed = true;
    s->focus = clicked;
    TextEntry::SetTyping(IsField(items[clicked]));
    if (!IsField(items[clicked]))
      Activate(s, items[clicked], view.screen);
    return;
  }
  // The pointer moving onto a button takes the focus there, as the D-pad would. A field takes it
  // on a click only, and keeps it while it is being typed into (DialogInput::PointerOn).
  if (hovered >= 0 && hovered < n && hovered != s->focus && !IsField(items[hovered]) &&
      !IsField(items[s->focus]))
  {
    s->focus = hovered;
    s->focus_changed = true;
  }
}
}  // namespace Orca::UX::BrawlOnlineSignIn
