// havel::ModifierMasks and IO::ParseModifiersAndFlags - ONE modifier bit
// layout for every backend.
//
// The defect this locks down: the non-evdev branch of
// ParseModifiersAndFlags() produced ModifierMasks::SHIFT for Shift and
// ModifierMasks::CONTROL for Ctrl, and ModifierMasks itself had SHIFT on
// bit 0 and CONTROL on bit 1. The evdev branch produced the bits inline
// instead - (1 << 0) for ctrl, (1 << 1) for shift - and the hotkey matchers
// (EventListener::CheckModifierMatch and HotkeyManager::checkModifierMatch)
// read that evdev layout.
//
// So the two layouts disagreed on the Ctrl/Shift bits, and the disagreement
// was invisible on the evdev path (both sides used the evdev layout) and
// fatal on the X11 path:
//
//   hotkey "^A"  (Ctrl)   -> hotkey.modifiers = CONTROL = (1 << 1)
//   matcher reads bit 1   -> "Shift"
//   => a Ctrl hotkey was matched as if it required Shift, and a Shift
//      hotkey was matched as if it required Ctrl.
//
// The fix aligns ModifierMasks with the evdev layout (Ctrl = bit 0,
// Shift = bit 1) and makes ParseModifiersAndFlags produce ModifierMasks for
// every backend.
//
// The test is a pure string -> bits mapping, so it needs no X server, no
// display and no timing side effects.
//
// gtest declares a helper named Bool(); <X11/Xlib.h> defines Bool as a
// macro. gtest must come first so its declaration is not rewritten by the
// macro.
#include <gtest/gtest.h>

#include "core/io/IO.hpp"
#include "core/io/IOBackend.hpp"
#include "core/io/EventListener.hpp"

using havel::IO;
using havel::EventListener;
using havel::ParsedHotkey;

// ModifierMasks is a NAMESPACE of constants, not a class - so there is no
// using-declaration for it; the constants are named in full below.
namespace Masks = havel::ModifierMasks;

namespace {

// The modifier bits of a parsed hotkey, as a set of names. Comparing names
// instead of raw bits keeps a failure message readable and states the
// intent: WHICH modifier was requested, not just "some bit differs".
std::string ModifierNames(int modifiers) {
  std::string names;
  auto append = [&names](const char *name) {
    if (!names.empty()) names += "+";
    names += name;
  };
  if (modifiers & Masks::CONTROL) append("ctrl");
  if (modifiers & Masks::SHIFT) append("shift");
  if (modifiers & Masks::ALT) append("alt");
  if (modifiers & Masks::META) append("meta");
  if (names.empty()) names = "none";
  return names;
}

} // namespace

TEST(ModifierMasks, CtrlAndShiftHaveDistinctBits) {
  // The whole defect is these two constants sitting on the same bits as
  // the inline evdev layout, so they must not alias each other.
  EXPECT_NE(Masks::CONTROL, Masks::SHIFT);
  EXPECT_EQ(Masks::CONTROL & Masks::SHIFT, 0);
}

// The layout every backend and every matcher agrees on.
TEST(ModifierMasks, LayoutIsCtrlShiftAltMeta) {
  EXPECT_EQ(Masks::CONTROL, 1 << 0);
  EXPECT_EQ(Masks::SHIFT, 1 << 1);
  EXPECT_EQ(Masks::ALT, 1 << 2);
  EXPECT_EQ(Masks::META, 1 << 3);
}

// The parse produces the SAME bits for the evdev path and for every other
// backend. Before the fix the two disagreed on the Ctrl/Shift bits.
TEST(ParseModifiersAndFlags, EvdevAndX11ProduceTheSameModifierBits) {
  struct Case {
    const char *input;
    const char *expected;
  };
  const Case cases[] = {
      {"ctrl+a", "ctrl"},
      {"shift+a", "shift"},
      {"ctrl+shift+a", "ctrl+shift"},
      {"alt+a", "alt"},
      {"meta+a", "meta"},
      {"win+a", "meta"},
      {"^a", "ctrl"},
      {"+a", "shift"},
      {"!a", "alt"},
      {"#a", "meta"},
  };

  for (const auto &c : cases) {
    const ParsedHotkey evdev = IO::ParseModifiersAndFlags(c.input, true);
    const ParsedHotkey x11 = IO::ParseModifiersAndFlags(c.input, false);
    EXPECT_EQ(ModifierNames(evdev.modifiers), c.expected)
        << "evdev parse of '" << c.input << "'";
    EXPECT_EQ(ModifierNames(x11.modifiers), c.expected)
        << "x11 parse of '" << c.input << "'";
    EXPECT_EQ(evdev.modifiers, x11.modifiers)
        << "evdev and x11 disagree on '" << c.input << "'";
  }
}

// The specific symptom: a Ctrl hotkey must request Ctrl, not Shift.
TEST(ParseModifiersAndFlags, CtrlHotkeyRequestsCtrlNotShift) {
  const ParsedHotkey parsed = IO::ParseModifiersAndFlags("^a", false);
  EXPECT_EQ(parsed.modifiers & Masks::CONTROL, Masks::CONTROL);
  EXPECT_EQ(parsed.modifiers & Masks::SHIFT, 0);
}

TEST(ParseModifiersAndFlags, ShiftHotkeyRequestsShiftNotCtrl) {
  const ParsedHotkey parsed = IO::ParseModifiersAndFlags("+a", false);
  EXPECT_EQ(parsed.modifiers & Masks::SHIFT, Masks::SHIFT);
  EXPECT_EQ(parsed.modifiers & Masks::CONTROL, 0);
}

// A hotkey with no modifier carries no modifier bits at all.
TEST(ParseModifiersAndFlags, NoModifierMeansNoBits) {
  const ParsedHotkey parsed = IO::ParseModifiersAndFlags("a", false);
  EXPECT_EQ(parsed.modifiers, 0);
}

// ---------------------------------------------------------------------------
// A plain-key hotkey must NOT match when a modifier is held.
//
// The defect: the hotkey dispatch loops guarded the modifier check with
// `if (hotkey.modifiers != 0)`, so a binding with no modifiers SKIPPED the
// check entirely and matched whatever was held. Pressing Alt+Print therefore
// ran both the `Print` binding and the `!Print` binding - one physical press,
// two actions.
//
// These pin the decision that replaced the guard: exact match is called for
// required == 0 too, and yields false whenever a modifier is down.
// ---------------------------------------------------------------------------

namespace {

// Modifier state with exactly the named modifiers held.
EventListener::ModifierState Holding(bool ctrl, bool shift, bool alt, bool meta) {
  EventListener::ModifierState s;
  s.leftCtrl = s.rightCtrl = ctrl;
  s.leftShift = s.rightShift = shift;
  s.leftAlt = s.rightAlt = alt;
  s.leftMeta = s.rightMeta = meta;
  return s;
}

} // namespace

namespace havel {

struct EventListenerRemapTestAccess {
  static int remap(EventListener &listener, int code, bool down) {
    return listener.RemapKey(code, down);
  }

  static void updateModifierState(EventListener &listener, int code, bool down) {
    listener.UpdateModifierState(code, down);
  }
};

} // namespace havel

// The reported symptom: Alt held, `Print` (no modifiers) registered.
TEST(ModifierMatch, PlainKeyDoesNotMatchWhenAltHeld) {
  const auto altHeld = Holding(false, false, true, false);
  EXPECT_FALSE(EventListener::ModifiersMatch(altHeld, 0, false))
      << "plain hotkey matched while Alt was held - it fires alongside its "
         "own Alt variant";
  // ...and the Alt variant still matches, so the press is not swallowed.
  EXPECT_TRUE(EventListener::ModifiersMatch(altHeld, Masks::ALT, false));
}

// Same for every single modifier, not just Alt.
TEST(ModifierMatch, PlainKeyDoesNotMatchWhenAnyModifierHeld) {
  for (const int mask : {Masks::CONTROL, Masks::SHIFT, Masks::ALT, Masks::META}) {
    EventListener::ModifierState s;
    if (mask == Masks::CONTROL) s.leftCtrl = true;
    if (mask == Masks::SHIFT) s.leftShift = true;
    if (mask == Masks::ALT) s.leftAlt = true;
    if (mask == Masks::META) s.leftMeta = true;
    EXPECT_FALSE(EventListener::ModifiersMatch(s, 0, false))
        << "plain hotkey matched with modifier bit " << mask << " held";
  }
}

// A plain key still fires with NO modifier held - the fix must not swallow it.
TEST(ModifierMatch, PlainKeyMatchesWithNothingHeld) {
  const auto noneHeld = Holding(false, false, false, false);
  EXPECT_TRUE(EventListener::ModifiersMatch(noneHeld, 0, false));
}

// Exact match still requires the exact set: Ctrl+Shift held does not satisfy
// a Ctrl-only hotkey.
TEST(ModifierMatch, ExactMatchRejectsExtraModifiers) {
  const auto ctrlShift = Holding(true, true, false, false);
  EXPECT_FALSE(EventListener::ModifiersMatch(ctrlShift, Masks::CONTROL, false));
  EXPECT_TRUE(EventListener::ModifiersMatch(ctrlShift, Masks::CONTROL | Masks::SHIFT, false));
}

// The escape hatch for "fire regardless of modifiers" is the wildcard flag,
// and it must keep working for a plain key.
TEST(ModifierMatch, WildcardStillMatchesPlainKeyWithModifiersHeld) {
  const auto ctrlHeld = Holding(true, false, false, false);
  EXPECT_TRUE(EventListener::ModifiersMatch(ctrlHeld, 0, true));
  EXPECT_TRUE(EventListener::ModifiersMatch(ctrlHeld, Masks::CONTROL, true));
}

// Both modifier variants stay distinct: Ctrl held satisfies Ctrl only, and
// does not satisfy Shift.
TEST(ModifierMatch, DistinctModifiersStayDistinct) {
  const auto ctrlHeld = Holding(true, false, false, false);
  EXPECT_TRUE(EventListener::ModifiersMatch(ctrlHeld, Masks::CONTROL, false));
  EXPECT_FALSE(EventListener::ModifiersMatch(ctrlHeld, Masks::SHIFT, false));
}

TEST(EventListenerRemap, ModifierStateUsesTheAlreadyMappedKey) {
  EventListener listener;
  listener.AddKeyRemap(KEY_LEFT, KEY_A);
  listener.AddKeyRemap(KEY_A, KEY_LEFTCTRL);

  const int mappedCode =
      havel::EventListenerRemapTestAccess::remap(listener, KEY_LEFT, true);
  ASSERT_EQ(mappedCode, KEY_A);
  havel::EventListenerRemapTestAccess::updateModifierState(listener, mappedCode, true);

  EXPECT_FALSE(listener.GetModifierState().IsCtrlPressed())
      << "modifier state must not apply a second remap to the resolved key";

  listener.AddKeyRemap(KEY_B, KEY_LEFTCTRL);
  const int mappedModifier =
      havel::EventListenerRemapTestAccess::remap(listener, KEY_B, true);
  havel::EventListenerRemapTestAccess::updateModifierState(listener, mappedModifier, true);
  EXPECT_TRUE(listener.GetModifierState().IsCtrlPressed());
}
