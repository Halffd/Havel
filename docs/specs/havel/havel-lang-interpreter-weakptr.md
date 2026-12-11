🔥 what your leak actually is

this part matters:

Environment::Define → unordered_map<string, Value>
Value → std::function (lambda)
lambda → captures Environment (shared_ptr)

you built:

Environment
  → Value
    → function
      → Environment

that’s a strong reference cycle, so:

refcount never hits 0

destructors never run

LeakSanitizer screams

program exits “cleanly” but memory is still alive

🧠 why your current fix made it worse

you added:

shared_ptr<std::function>

so now it’s:

Environment
  → Value
    → shared_ptr
      → function
        → shared_ptr<Environment>

you didn’t break the cycle

you made it more expensive + harder to see

📍 the leak traces confirm it
1. environment map never freed
unordered_map<string, HavelValue>

→ classic sign envs are still alive at shutdown

2. hotkey system holding lambdas
HotkeyManager::AddContextualHotkey
ConditionalHotkeyManager::AddConditionalHotkey

these store:

std::function<void()>

those closures probably capture:

interpreter

environment

values

so now you also have:

HotkeyManager → lambda → Environment → ...

so even if you fix interpreter cycles, host system is pinning them alive

⚠️ the real bug is NOT just one cycle

you have two independent retention systems:

1. interpreter cycle (language-level)

closures capturing env

env storing closures

2. host system retention (external)

hotkeys storing lambdas forever

those lambdas capturing interpreter state

✅ what actually fixes this (no fluff)
✅ step 1 — revert this immediately
shared_ptr<std::function>

back to:

using BuiltinFunction = std::function<...>;

this removes:

extra indirection

cache misses

pointless heap alloc

✅ step 2 — break closure → environment ownership

THIS is the real fix

never capture shared_ptr<Environment> in lambdas

instead:

std::weak_ptr<Environment> weakEnv = closureEnv;

auto lambda = [this, weakEnv](...) {
    auto env = weakEnv.lock();
    if (!env) {
        return RuntimeError("Environment expired");
    }

    // use env
};

now:

Environment → Value → function -X-> Environment

cycle broken

✅ step 3 — hotkey system must NOT own interpreter state

this is your second leak source

right now:

HotkeyManager stores std::function<void()>

and that function captures everything

bad.

fix:

either:

option A (cleanest)

store weak refs inside hotkey:

std::weak_ptr<Interpreter> interp;

auto fn = [interp]() {
    if (auto i = interp.lock()) {
        i->Execute(...);
    }
};
option B (even better)

decouple completely:

Hotkey → sends event
Interpreter → handles event

no lambda capturing interpreter at all

✅ step 4 — explicit teardown (you’re missing this)

your logs show:

Hotkey interpreter cleared
Shutting down MPV controller

but you never:

clear environments

clear global scope

unregister hotkeys properly

you need:

environment->Clear();
hotkeyManager->Clear();

otherwise long-lived systems keep references alive

🧪 quick sanity test after fixes

after applying:

no shared_ptr in Value functions

weak_ptr for env capture

hotkeys not owning interpreter

run again → LeakSanitizer should drop massively or go to zero

💀 brutal truth

you accidentally built:

a mini GC problem… without a GC

reference counting cannot handle cycles

every scripting language you listed earlier solves this by:

tracing GC (Lua, Python, JVM)

or strict ownership rules

you’re currently in the worst middle ground:

refcounting

closures

long-lived host callbacks

🧠 strategic take

you’ve hit the exact wall where languages go:

“fine, we need a GC or strict lifetime model”

you can still avoid GC if you:

aggressively use weak_ptr for closures

treat host callbacks as non-owning

enforce clear ownership boundaries

but if you ignore this, leaks will multiply fast

🧷 priority order (do this, not everything at once)

revert shared_ptrstd::function

weak_ptr for closure env

fix hotkey capture (this is BIG)

add explicit teardown