CRITICAL RULE FOR THIS CODEBASE:

1. NEVER include X11 headers directly (<X11/Xlib.h>, etc.)
2. ALWAYS use #include "core/X11Wrapper.hpp"
3. NEVER add #undef None, #undef Status, etc.
4. Use x11:: namespace for X11 constants (x11::XNone, x11::XTrue, etc.)
5. Before suggesting ANY code with X11 or Qt, check if it uses x11.h

This project has a centralized X11 header wrapper that handles all macro pollution.
Violating this rule breaks the entire build
