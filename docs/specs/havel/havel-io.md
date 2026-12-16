@tree src
@include/*
@src/core/*
@src/core/io/*

# IO refactor
Make IO use a single Evdev listener, implementing mouse, keboard, joystick and other devices in same function
Make a universal key/button map(supporting x11, evdev, windows) unifying all mappings(for keybard, mouse, joystick), with every key in
remove unused functions/variables

# Combo upgrade
Make a universal combo with any key/button/event supported
supporting all
io.Hotkey("@LButton & RButton", []())
io.Hotkey("@LButton & RButton & R", []())
io.Hotkey("@^RButton", []())
io.Hotkey("@RShift & WheelDown", []())
io.Hotkey("@JK_A & JK_B", []())
io.Hotkey("@CapsLock & W", []())
io.Hotkey("@JoytickA & @JoytickY", []())

# Repeat interval
Support setting custom repeat intervals to hotkeys, like io.Hotkey("@LAlt:850", [this]() lalt every 850ms
