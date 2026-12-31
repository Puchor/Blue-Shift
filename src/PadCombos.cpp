#include "PadCombos.h"

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <utility>

#include "GameInput.h"
#include "InputEventPlus.h"
#include "InputMapper.h"
#include "PlayerNumber.h"
#include "Preference.h"
#include "RageTimer.h"

// What triggers each function: "Up+Down", "Left+Right", "Up+Left", "Up+Right",
// "Down+Left", "Down+Right", "Up Up", "Down Down", "Left Left", "Right Right",
// or empty for nothing.
static Preference<std::string> g_sStart("PadComboStart", "Up+Down");
static Preference<std::string> g_sBack("PadComboBack", "Left+Right");
static Preference<std::string> g_sSelect("PadComboSelect", "");
static Preference<std::string> g_sNext("PadComboNext", "");
// Some pads present themselves as a keyboard, and can't be told apart from one.
// Longer is easier for the player, but every single step also reacts later.
static Preference<float> g_fTime("PadComboTimeScale", 1.0f);
static Preference<bool> g_bKeyboardPads("PadCombosOnKeyboard", false);

namespace {
const float CHORD_SECONDS = 0.12f;
const float DOUBLE_SECONDS = 0.30f;

enum Dir { UP, DOWN, LEFT, RIGHT, NUM_DIR, NO_DIR };

const char* DIR_NAMES[NUM_DIR] = {"Up", "Down", "Left", "Right"};

struct Held {
  InputEventPlus event;
  Dir dir;
  RageTimer since;
  float limit;
  bool released = false;
  InputEventPlus releaseEvent;
};

struct PlayerState {
  std::array<bool, NUM_DIR> down{};
  std::array<GameInput, NUM_DIR> gameInput{};
  // The rest of a press that has already been used for a combo.
  std::array<bool, NUM_DIR> swallow{};
  std::optional<Held> held;
};
std::array<PlayerState, NUM_PLAYERS> g_State;

Dir ToDir(GameButton gb) {
  switch (gb) {
    case GAME_BUTTON_MENUUP:
      return UP;
    case GAME_BUTTON_MENUDOWN:
      return DOWN;
    case GAME_BUTTON_MENULEFT:
      return LEFT;
    case GAME_BUTTON_MENURIGHT:
      return RIGHT;
    default:
      return NO_DIR;
  }
}

bool IsDancePad(const DeviceInput& di) {
  if (di.device == DEVICE_KEYBOARD) {
    return g_bKeyboardPads;
  }
  return di.IsJoystick() && !INPUTMAPPER->IsGamepadDevice(di.device);
}

bool IsOpposite(Dir a, Dir b) { return a != b && a / 2 == b / 2; }

const std::pair<Preference<std::string>*, GameButton> FUNCTIONS[] = {
    {&g_sStart, GAME_BUTTON_START},
    {&g_sBack, GAME_BUTTON_BACK},
    {&g_sSelect, GAME_BUTTON_SELECT},
    {&g_sNext, GAME_BUTTON_EFFECT_UP},
};

GameButton FindChord(Dir a, Dir b) {
  const std::string s1 = std::string(DIR_NAMES[a]) + "+" + DIR_NAMES[b];
  const std::string s2 = std::string(DIR_NAMES[b]) + "+" + DIR_NAMES[a];
  for (const auto& [pref, gb] : FUNCTIONS) {
    if (pref->Get() == s1 || pref->Get() == s2) {
      return gb;
    }
  }
  return GameButton_Invalid;
}

GameButton FindDouble(Dir d) {
  const std::string s = std::string(DIR_NAMES[d]) + " " + DIR_NAMES[d];
  for (const auto& [pref, gb] : FUNCTIONS) {
    if (pref->Get() == s) {
      return gb;
    }
  }
  return GameButton_Invalid;
}

bool InAnyChord(Dir d) {
  for (int i = 0; i < NUM_DIR; ++i) {
    if (i != d && FindChord(d, (Dir)i) != GameButton_Invalid) {
      return true;
    }
  }
  return false;
}

void Press(
    const InputEventPlus& from, GameButton gb, const PadCombos::Sender& send) {
  InputEventPlus input = from;
  input.GameI = GameInput(from.GameI.controller, gb);
  input.MenuI = gb;
  input.type = IET_FIRST_PRESS;
  send(input);
  input.type = IET_RELEASE;
  send(input);
}

void Swallow(PlayerState& state, Dir d) {
  state.swallow[d] = true;
  INPUTMAPPER->PretendState(state.gameInput[d], false);
}

void Flush(PlayerState& state, const PadCombos::Sender& send) {
  if (!state.held) {
    return;
  }
  // Sending can lead back here, for example through a screen change.
  const Held held = *state.held;
  state.held.reset();
  if (held.released) {
    // Screens also look at which buttons are down right now.
    INPUTMAPPER->PretendState(held.event.GameI, true);
    send(held.event);
    INPUTMAPPER->StopPretending(held.event.GameI);
    send(held.releaseEvent);
  } else {
    INPUTMAPPER->StopPretending(held.event.GameI);
    send(held.event);
  }
}
}  // namespace

bool PadCombos::Handle(const InputEventPlus& input, const Sender& send) {
  const Dir d = ToDir(input.MenuI);
  if (d == NO_DIR || input.pn >= NUM_PLAYERS ||
      !IsDancePad(input.DeviceI)) {
    return false;
  }

  PlayerState& state = g_State[input.pn];

  if (input.type == IET_RELEASE) {
    state.down[d] = false;
    INPUTMAPPER->StopPretending(input.GameI);
    if (state.swallow[d]) {
      state.swallow[d] = false;
      return true;
    }
    if (state.held && state.held->dir == d) {
      state.held->released = true;
      state.held->releaseEvent = input;
      // A short tap can't become a chord any more, only a double tap.
      if (FindDouble(d) == GameButton_Invalid) {
        Flush(state, send);
      }
      return true;
    }
    return false;
  }

  if (input.type == IET_REPEAT) {
    return state.swallow[d] || (state.held && state.held->dir == d);
  }

  // First press
  state.down[d] = true;
  state.gameInput[d] = input.GameI;
  if (state.held) {
    const Dir first = state.held->dir;
    if (first == d) {
      const GameButton gb = FindDouble(d);
      if (gb != GameButton_Invalid) {
        state.held.reset();
        Swallow(state, d);
        Press(input, gb, send);
        return true;
      }
    } else if (!state.held->released) {
      const GameButton gb = FindChord(first, d);
      if (gb != GameButton_Invalid) {
        state.held.reset();
        Swallow(state, first);
        Swallow(state, d);
        Press(input, gb, send);
        return true;
      }
    }
    Flush(state, send);
  }

  // The first foot came down so early that its arrow was already sent.
  for (int i = 0; i < NUM_DIR; ++i) {
    const Dir other = (Dir)i;
    if (other == d || !state.down[other] || state.swallow[other]) {
      continue;
    }
    const GameButton gb = FindChord(other, d);
    if (gb == GameButton_Invalid) {
      continue;
    }
    Swallow(state, other);
    if (IsOpposite(other, d)) {
      send(input);  // takes back the move of the first arrow
    }
    Swallow(state, d);
    Press(input, gb, send);
    return true;
  }

  const bool bDouble = FindDouble(d) != GameButton_Invalid;
  if (!bDouble && !InAnyChord(d)) {
    return false;
  }
  Held held;
  held.event = input;
  held.dir = d;
  held.limit = (bDouble ? DOUBLE_SECONDS : CHORD_SECONDS) *
               std::clamp(g_fTime.Get(), 0.5f, 4.0f);
  state.held = held;
  INPUTMAPPER->PretendState(input.GameI, false);
  return true;
}

void PadCombos::Update(const Sender& send) {
  for (PlayerState& state : g_State) {
    if (state.held && state.held->since.Ago() >= state.held->limit) {
      Flush(state, send);
    }
  }
}

void PadCombos::Reset() {
  g_State = {};
  INPUTMAPPER->StopPretending();
}
