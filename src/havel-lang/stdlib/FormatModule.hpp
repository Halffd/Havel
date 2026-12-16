#pragma once
#include "havel-lang/compiler/vm/VMApi.hpp"
#include "../common/Export.hpp"

namespace havel::stdlib {

// Shared serialization for the state and config modules.
//
// Four formats, one code path: a format is detected from a file extension or
// chosen explicitly, and every format converts through the same Havel-Value
// <-> json boundary. INI is handled natively (its flat key/value model needs
// no dependency); TOML and YAML use toml++ and yaml-cpp when the build found
// them, and degrade to an explicit error when it did not.
//
// Default is TOML: it is the format that keeps the value types a config needs
// (ints, floats, bools, strings, arrays, tables) with a syntax humans can edit
// by hand.

// Serialize a Havel value to text in `format`. Throws on an unsupported
// format or a dependency that is not compiled in.
HAVEL_EXPORT std::string formatSerialize(const compiler::VMApi &api, const compiler::Value &value,
                             const std::string &format);

// Parse text in `format` into a Havel value. Throws on malformed input, so a
// caller can report the file and line rather than silently discarding it.
HAVEL_EXPORT compiler::Value formatParse(const compiler::VMApi &api, const std::string &text,
                             const std::string &format);

// Extension for a format name ("toml" -> ".toml"), without the leading dot
// for the default's empty lookup.
HAVEL_EXPORT std::string formatExtension(const std::string &format);

// Format implied by a path's extension, or "" when the extension says nothing
// (and the caller must supply one).
HAVEL_EXPORT std::string formatFromPath(const std::string &path);

// The default format, from HAVEL_FORMAT if set, else "toml".
HAVEL_EXPORT std::string formatDefault();

} // namespace havel::stdlib