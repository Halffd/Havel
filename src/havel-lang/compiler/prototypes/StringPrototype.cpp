#include "PrototypeRegistry.hpp"
#include <cstdio>
#include <regex>
#include <sstream>

namespace havel::compiler::prototypes {

// Helper: extract string from a Value
static std::string extractString(VM& vm, const Value& v) {
  if (v.isStringValId()) {
      if (vm.getCurrentChunk()) return vm.getCurrentChunk()->getString(v.asStringValId());
      auto mc = vm.getMainChunk();
      if (mc) return mc->getString(v.asStringValId());
  }
  if (v.isRegexValId()) {
      if (vm.getCurrentChunk()) return vm.getCurrentChunk()->getString(v.asRegexValId());
      auto mc = vm.getMainChunk();
      if (mc) return mc->getString(v.asRegexValId());
  }
  if (v.isStringId() && vm.getHeap().string(v.asStringId())) return *vm.getHeap().string(v.asStringId());
  return "";
}

static std::string extractStringArg(VM& vm, const std::vector<Value>& args, size_t i, const std::string& fallback) {
  if (i >= args.size()) return fallback;
  if (args[i].isStringValId()) {
      if (vm.getCurrentChunk()) return vm.getCurrentChunk()->getString(args[i].asStringValId());
      auto mc = vm.getMainChunk();
      if (mc) return mc->getString(args[i].asStringValId());
  }
  if (args[i].isRegexValId()) {
      if (vm.getCurrentChunk()) return vm.getCurrentChunk()->getString(args[i].asRegexValId());
      auto mc = vm.getMainChunk();
      if (mc) return mc->getString(args[i].asRegexValId());
  }
  if (args[i].isStringId() && vm.getHeap().string(args[i].asStringId())) return *vm.getHeap().string(args[i].asStringId());
  return fallback;
}

// Helper: allocate a string on the heap
static Value makeString(VM& vm, std::string s) {
  auto ref = vm.getHeap().allocateString(std::move(s));
  return Value::makeStringId(ref.id);
}

// Helper: allocate an array on the heap
static Value makeArray(VM& vm, const std::vector<Value>& items) {
  auto arrRef = vm.getHeap().allocateArray();
  auto* arr = vm.getHeap().array(arrRef.id);
  for (const auto& item : items) {
    arr->push_back(item);
  }
  return Value::makeArrayId(arrRef.id);
}

static const std::string& trimWhitespace() {
  static const std::string ws = " \t\n\r\f\v";
  return ws;
}

void registerStringPrototype(VM& vm) {
  auto regProto = [&vm](const std::string& method, size_t arity, BytecodeHostFunction fn) {
    vm.registerHostFunction("string." + method, arity, std::move(fn));
    vm.registerPrototypeMethodByName("string", method, "string." + method);
  };

  // Variable-arity helper
  auto regProtoVar = [&vm](const std::string& method, BytecodeHostFunction fn) {
    vm.registerHostFunction("string." + method, std::move(fn));
    vm.registerPrototypeMethodByName("string", method, "string." + method);
  };

  // Also register capital as a standalone host function for use in pipes
  vm.registerHostFunction("capital", 1, [&vm](const std::vector<Value>& args) {
    if (args.empty()) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    if (s.empty()) { auto ref = vm.getHeap().allocateString(""); return Value::makeStringId(ref.id); }
    s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
    auto ref = vm.getHeap().allocateString(std::move(s));
    return Value::makeStringId(ref.id);
  });

   regProto("len", 1, [&vm](const std::vector<Value>& args) {
      if (args.empty()) return Value::makeInt(0);
      return Value::makeInt(static_cast<int64_t>(extractString(vm, args[0]).size()));
   });
   vm.registerPrototypeMethodByName("string", "length", "string.len");

  regProto("upper", 1, [&vm](const std::vector<Value>& args) {
    if (args.empty()) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    if (s.empty()) return makeString(vm, "");
    for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    auto ref = vm.getHeap().allocateString(std::move(s));
    return Value::makeStringId(ref.id);
  });

  regProto("lower", 1, [&vm](const std::vector<Value>& args) {
    if (args.empty()) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    if (s.empty()) return makeString(vm, "");
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    auto ref = vm.getHeap().allocateString(std::move(s));
    return Value::makeStringId(ref.id);
  });

  // `lines`: split text into an array of lines (a trailing newline does not
  // produce an empty last element). The bash `cat f | wc -l` shape:
  // fs.read(path).lines() | count. Non-string receivers (e.g. a process
  // result from `cmd`) stringify first, so `cmd` | lines works.
  auto linesOf = [&vm](const Value& receiver) -> Value {
    std::string s = extractString(vm, receiver);
    if (s.empty() && !receiver.isNull() && !receiver.isStringValId() &&
        !receiver.isStringId()) {
      s = vm.toString(receiver);
    }
    auto arrRef = vm.getHeap().allocateArray();
    auto* arr = vm.getHeap().array(arrRef.id);
    if (arr) {
      size_t start = 0;
      while (start < s.size()) {
        size_t nl = s.find('\n', start);
        if (nl == std::string::npos) {
          arr->push_back(makeString(vm, s.substr(start)));
          break;
        }
        arr->push_back(makeString(vm, s.substr(start, nl - start)));
        start = nl + 1;
      }
    }
    return Value::makeArrayId(arrRef.id);
  };
  regProtoVar("lines", [&vm, linesOf](const std::vector<Value>& args) {
    if (args.empty()) return Value::makeNull();
    return linesOf(args[0]);
  });
  // Standalone alias so `... | lines` also resolves as a plain function.
  vm.registerHostFunction("lines", 1, [&vm, linesOf](const std::vector<Value>& args) {
    if (args.empty()) return Value::makeNull();
    return linesOf(args[0]);
  });

  regProto("has", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeBool(false);
    std::string s = extractString(vm, args[0]), sub = extractStringArg(vm, args, 1, "");
    return Value::makeBool(!s.empty() && !sub.empty() && s.find(sub) != std::string::npos);
  });

  regProto("includes", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeBool(false);
    std::string s = extractString(vm, args[0]), sub = extractStringArg(vm, args, 1, "");
    return Value::makeBool(!s.empty() && !sub.empty() && s.find(sub) != std::string::npos);
  });

  regProtoVar("split", [&vm](const std::vector<Value>& args) {
    if (args.empty()) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    std::string delim;
    if (args.size() > 1) {
      delim = extractStringArg(vm, args, 1, "");
    }

    // Check if delimiter is a regex string
    bool isRegex = !delim.empty() && delim.front() == '/' && delim.size() > 2 && delim.back() == '/';
    if (isRegex) {
      std::string regexPattern = delim.substr(1, delim.size() - 2);
      try {
        std::regex re(regexPattern);
        std::vector<Value> parts;
        auto it = std::sregex_token_iterator(s.begin(), s.end(), re, -1);
        auto end = std::sregex_token_iterator();
        while (it != end) {
          parts.push_back(makeString(vm, *it));
          ++it;
        }
        return makeArray(vm, parts);
      } catch (const std::regex_error&) {
        // Fall back to plain string split
      }
    }

    // Plain string split
    auto arrRef = vm.getHeap().allocateArray();
    auto* arr = vm.getHeap().array(arrRef.id);
    if (delim.empty()) {
      for (char c : s) {
        char buf[2] = {c, '\0'};
        arr->push_back(makeString(vm, buf));
      }
      return Value::makeArrayId(arrRef.id);
    }
    size_t pos = 0, prev = 0;
    while ((pos = s.find(delim, prev)) != std::string::npos) {
      arr->push_back(makeString(vm, s.substr(prev, pos - prev)));
      prev = pos + delim.size();
    }
    arr->push_back(makeString(vm, s.substr(prev)));
    return Value::makeArrayId(arrRef.id);
  });

  regProto("trim", 1, [&vm](const std::vector<Value>& args) {
    if (args.empty()) return makeString(vm, "");
    std::string s = extractString(vm, args[0]);
    size_t start = s.find_first_not_of(trimWhitespace());
    if (start == std::string::npos) return makeString(vm, "");
    size_t end = s.find_last_not_of(trimWhitespace());
    return makeString(vm, s.substr(start, end - start + 1));
  });

  regProto("trimStart", 1, [&vm](const std::vector<Value>& args) {
    if (args.empty()) return makeString(vm, "");
    std::string s = extractString(vm, args[0]);
    size_t start = s.find_first_not_of(trimWhitespace());
    if (start == std::string::npos) return makeString(vm, "");
    return makeString(vm, s.substr(start));
  });

  regProto("trimEnd", 1, [&vm](const std::vector<Value>& args) {
    if (args.empty()) return makeString(vm, "");
    std::string s = extractString(vm, args[0]);
    size_t end = s.find_last_not_of(trimWhitespace());
    if (end == std::string::npos) return makeString(vm, "");
    return makeString(vm, s.substr(0, end + 1));
  });

  regProto("capital", 1, [&vm](const std::vector<Value>& args) {
    if (args.empty()) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    if (s.empty()) { auto ref = vm.getHeap().allocateString(""); return Value::makeStringId(ref.id); }
    s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
    auto ref = vm.getHeap().allocateString(std::move(s));
    return Value::makeStringId(ref.id);
  });

regProto("codePointAt", 2, [&vm](const std::vector<Value>& args) {
        if (args.size() < 2) return Value::makeInt(-1);
        std::string s = extractString(vm, args[0]);
        int64_t idx = args[1].isInt() ? args[1].asInt() : 0;
        size_t bytePos = 0;
        int64_t cpIdx = 0;
        while (bytePos < s.size() && cpIdx < idx) {
            unsigned char c = static_cast<unsigned char>(s[bytePos]);
            if (c < 0x80) bytePos += 1;
            else if ((c & 0xE0) == 0xC0) bytePos += 2;
            else if ((c & 0xF0) == 0xE0) bytePos += 3;
            else if ((c & 0xF8) == 0xF0) bytePos += 4;
            else bytePos += 1;
            cpIdx++;
        }
        if (bytePos >= s.size()) return Value::makeInt(-1);
        unsigned char c = static_cast<unsigned char>(s[bytePos]);
        int32_t codepoint;
        size_t cpLen;
        if (c < 0x80) { codepoint = c; cpLen = 1; }
        else if ((c & 0xE0) == 0xC0) { codepoint = (c & 0x1F); cpLen = 2; }
        else if ((c & 0xF0) == 0xE0) { codepoint = (c & 0x0F); cpLen = 3; }
        else if ((c & 0xF8) == 0xF0) { codepoint = (c & 0x07); cpLen = 4; }
        else { codepoint = c; cpLen = 1; }
        for (size_t i = 1; i < cpLen && bytePos + i < s.size(); ++i) {
            codepoint = (codepoint << 6) | (static_cast<unsigned char>(s[bytePos + i]) & 0x3F);
        }
        return Value::makeInt(static_cast<int64_t>(codepoint));
    });

    regProto("cpAtByte", 2, [&vm](const std::vector<Value>& args) {
        if (args.size() < 2) return Value::makeInt(-1);
        std::string s = extractString(vm, args[0]);
        int64_t bytePos = args[1].isInt() ? args[1].asInt() : 0;
        if (bytePos < 0 || static_cast<size_t>(bytePos) >= s.size()) return Value::makeInt(-1);
        unsigned char c = static_cast<unsigned char>(s[static_cast<size_t>(bytePos)]);
        int32_t codepoint;
        size_t cpLen;
        if (c < 0x80) { codepoint = c; cpLen = 1; }
        else if ((c & 0xE0) == 0xC0) { codepoint = (c & 0x1F); cpLen = 2; }
        else if ((c & 0xF0) == 0xE0) { codepoint = (c & 0x0F); cpLen = 3; }
        else if ((c & 0xF8) == 0xF0) { codepoint = (c & 0x07); cpLen = 4; }
        else { codepoint = c; cpLen = 1; }
        for (size_t i = 1; i < cpLen && static_cast<size_t>(bytePos) + i < s.size(); ++i) {
            codepoint = (codepoint << 6) | (static_cast<unsigned char>(s[static_cast<size_t>(bytePos) + i]) & 0x3F);
        }
        return Value::makeInt(static_cast<int64_t>(codepoint));
    });

    regProto("cpByteLen", 2, [&vm](const std::vector<Value>& args) {
        if (args.size() < 2) return Value::makeInt(0);
        std::string s = extractString(vm, args[0]);
        int64_t bytePos = args[1].isInt() ? args[1].asInt() : 0;
        if (bytePos < 0 || static_cast<size_t>(bytePos) >= s.size()) return Value::makeInt(0);
        unsigned char c = static_cast<unsigned char>(s[static_cast<size_t>(bytePos)]);
        if (c < 0x80) return Value::makeInt(1);
        else if ((c & 0xE0) == 0xC0) return Value::makeInt(2);
        else if ((c & 0xF0) == 0xE0) return Value::makeInt(3);
        else if ((c & 0xF8) == 0xF0) return Value::makeInt(4);
        return Value::makeInt(1);
    });

    regProtoVar("sub", [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    int64_t start = args[1].isInt() ? args[1].asInt() : 0;
    if (start < 0) start = std::max(static_cast<int64_t>(0), static_cast<int64_t>(s.size()) + start);
    int64_t len = (args.size() > 2 && args[2].isInt()) ? args[2].asInt() : static_cast<int64_t>(s.size()) - start;
    if (static_cast<size_t>(start) >= s.size()) {
      auto ref = vm.getHeap().allocateString("");
      return Value::makeStringId(ref.id);
    }
    if (len < 0) len = 0;
    if (static_cast<size_t>(start + len) > s.size()) len = s.size() - start;
    auto ref = vm.getHeap().allocateString(s.substr(static_cast<size_t>(start), static_cast<size_t>(len)));
    return Value::makeStringId(ref.id);
  });

  regProto("startsWith", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeBool(false);
    std::string s = extractString(vm, args[0]), prefix = extractStringArg(vm, args, 1, "");
    return Value::makeBool(s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0);
  });

  regProto("endsWith", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeBool(false);
    std::string s = extractString(vm, args[0]), suffix = extractStringArg(vm, args, 1, "");
    if (s.size() < suffix.size()) return Value::makeBool(false);
    return Value::makeBool(s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0);
  });

  regProto("repeat", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    int64_t count = args[1].isInt() ? args[1].asInt() : 0;
    if (count <= 0) { auto ref = vm.getHeap().allocateString(""); return Value::makeStringId(ref.id); }
    std::string result;
    result.reserve(s.size() * count);
    for (int64_t i = 0; i < count; ++i) result += s;
    auto ref = vm.getHeap().allocateString(std::move(result));
    return Value::makeStringId(ref.id);
  });

  regProto("padStart", 3, [&vm](const std::vector<Value>& args) {
    if (args.size() < 3) return Value::makeNull();
    std::string s = extractString(vm, args[0]), pad = extractStringArg(vm, args, 2, " ");
    int64_t targetLen = args[1].isInt() ? args[1].asInt() : static_cast<int64_t>(s.size());
    if (static_cast<int64_t>(s.size()) >= targetLen) { auto ref = vm.getHeap().allocateString(s); return Value::makeStringId(ref.id); }
    std::string result;
    result.reserve(targetLen);
    int64_t needed = targetLen - s.size();
    while (static_cast<int64_t>(result.size()) < needed) result += pad;
    result.resize(needed);
    result += s;
    auto ref = vm.getHeap().allocateString(std::move(result));
    return Value::makeStringId(ref.id);
  });

  regProto("padEnd", 3, [&vm](const std::vector<Value>& args) {
    if (args.size() < 3) return Value::makeNull();
    std::string s = extractString(vm, args[0]), pad = extractStringArg(vm, args, 2, " ");
    int64_t targetLen = args[1].isInt() ? args[1].asInt() : static_cast<int64_t>(s.size());
    if (static_cast<int64_t>(s.size()) >= targetLen) { auto ref = vm.getHeap().allocateString(s); return Value::makeStringId(ref.id); }
    std::string result = s;
    result.reserve(targetLen);
    while (static_cast<int64_t>(result.size()) < targetLen) result += pad;
    result.resize(targetLen);
    auto ref = vm.getHeap().allocateString(std::move(result));
    return Value::makeStringId(ref.id);
  });

  regProto("left", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    int64_t n = args[1].isInt() ? args[1].asInt() : 0;
    if (n <= 0) { auto ref = vm.getHeap().allocateString(""); return Value::makeStringId(ref.id); }
    if (n > static_cast<int64_t>(s.size())) n = s.size();
    auto ref = vm.getHeap().allocateString(s.substr(0, n));
    return Value::makeStringId(ref.id);
  });

  regProto("right", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    int64_t n = args[1].isInt() ? args[1].asInt() : 0;
    if (n <= 0) { auto ref = vm.getHeap().allocateString(""); return Value::makeStringId(ref.id); }
    if (n > static_cast<int64_t>(s.size())) n = s.size();
    auto ref = vm.getHeap().allocateString(s.substr(s.size() - n));
    return Value::makeStringId(ref.id);
  });

  regProto("count", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeInt(0);
    std::string s = extractString(vm, args[0]), sub = extractStringArg(vm, args, 1, "");
    if (sub.empty()) return Value::makeInt(0);
    int64_t count = 0;
    size_t pos = 0;
    while ((pos = s.find(sub, pos)) != std::string::npos) { count++; pos += sub.size(); }
    return Value::makeInt(count);
  });

  regProto("indexOf", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeInt(-1);
    std::string s = extractString(vm, args[0]), sub = extractStringArg(vm, args, 1, "");
    size_t pos = s.find(sub);
    return Value::makeInt(pos == std::string::npos ? -1 : static_cast<int64_t>(pos));
  });

regProtoVar("find", [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeInt(-1);
    std::string s = extractString(vm, args[0]), sub = extractStringArg(vm, args, 1, "");
    size_t start = 0;
    if (args.size() >= 3 && args[2].isInt()) start = static_cast<size_t>(std::max<int64_t>(0, args[2].asInt()));
    size_t pos = s.find(sub, start);
    if (pos == std::string::npos) return Value::makeInt(-1);
    return Value::makeInt(static_cast<int64_t>(pos));
});

	regProto("lastIndexOf", 2, [&vm](const std::vector<Value>& args) {
		if (args.size() < 2) return Value::makeInt(-1);
		std::string s = extractString(vm, args[0]), sub = extractStringArg(vm, args, 1, "");
		size_t pos = s.rfind(sub);
		return Value::makeInt(pos == std::string::npos ? -1 : static_cast<int64_t>(pos));
	});

	regProto("findLast", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeInt(-1);
    if (args[1].isFunctionObjId() || args[1].isClosureId()) {
        std::string s = extractString(vm, args[0]);
        for (size_t i = s.size(); i-- > 0;) {
            auto predResult = vm.call(args[1], {makeString(vm, std::string(1, s[i]))});
            if (vm.toBoolPublic(predResult)) return makeString(vm, std::string(1, s[i]));
        }
    } else {
        std::string s = extractString(vm, args[0]), sub = extractStringArg(vm, args, 1, "");
        size_t pos = s.rfind(sub);
        return Value::makeInt(pos == std::string::npos ? -1 : static_cast<int64_t>(pos));
    }
    return Value::makeInt(-1);
});

	regProto("findLastIndex", 2, [&vm](const std::vector<Value>& args) {
		if (args.size() < 2) return Value::makeInt(-1);
		if (args[1].isFunctionObjId() || args[1].isClosureId()) {
			std::string s = extractString(vm, args[0]);
			for (size_t i = s.size(); i-- > 0;) {
				auto predResult = vm.call(args[1], {makeString(vm, std::string(1, s[i]))});
				if (vm.toBoolPublic(predResult)) return Value::makeInt(static_cast<int64_t>(i));
			}
		} else {
			std::string s = extractString(vm, args[0]), sub = extractStringArg(vm, args, 1, "");
			size_t pos = s.rfind(sub);
			return Value::makeInt(pos == std::string::npos ? -1 : static_cast<int64_t>(pos));
		}
		return Value::makeInt(-1);
	});

  regProto("replace", 3, [&vm](const std::vector<Value>& args) {
    if (args.size() < 3) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    std::string pattern = extractStringArg(vm, args, 1, "");
    std::string replacement = extractStringArg(vm, args, 2, "");

    // Check if pattern is a regex string (has regex flags marker or looks like /pattern/)
    bool isRegex = !pattern.empty() && pattern.front() == '/' && pattern.size() > 2 && pattern.back() == '/';
    if (isRegex) {
      std::string regexPattern = pattern.substr(1, pattern.size() - 2);
      try {
        std::regex re(regexPattern);
        std::string result = std::regex_replace(s, re, replacement);
        return makeString(vm, std::move(result));
      } catch (const std::regex_error&) {
        return Value::makeNull();
      }
    }

    // Plain string replacement (first occurrence)
    size_t pos = s.find(pattern);
    if (pos == std::string::npos) return makeString(vm, s);
    s.replace(pos, pattern.size(), replacement);
    return makeString(vm, std::move(s));
  });

  // match: "hello".match(r"l+") -> 2 (first match index) or null
  // Also: r"l+".match("hello") -> 2 (pattern as receiver)
  // Also returns array of all match groups when there are captures
  regProto("match", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeNull();

    std::string receiver = extractString(vm, args[0]);
    std::string argument = extractStringArg(vm, args, 1, "");

    // Detect if receiver is a regex string literal using type tag
    // If so, receiver is the pattern and argument is the text to search
    // Otherwise, receiver is the text and argument is the pattern
    bool receiverIsPattern = args[0].isRegexValId();
    bool argumentIsPattern = args[1].isRegexValId();

    std::string text, pattern;
    if (receiverIsPattern) {
      // r"pattern".match("text") - receiver is the regex pattern
      text = argument;
      pattern = receiver;
    } else if (argumentIsPattern) {
      // "text".match(r"pattern") - argument is the regex pattern
      text = receiver;
      pattern = argument;
    } else {
      // Neither is marked as regex - treat receiver as text, argument as pattern
      text = receiver;
      pattern = argument;
    }

    // Check if pattern is a regex string with /.../ delimiters
    bool isRegexLiteral = !pattern.empty() && pattern.front() == '/' && pattern.size() > 2 && pattern.back() == '/';
    std::string regexPattern;
    if (isRegexLiteral) {
      regexPattern = pattern.substr(1, pattern.size() - 2);
    } else if (receiverIsPattern || argumentIsPattern) {
      regexPattern = pattern;
    } else {
      regexPattern = std::regex_replace(pattern, std::regex(R"([.^$|()\[\]{}*+?])"), R"(\$&)");
    }

    try {
      std::regex re(regexPattern);
      std::smatch m;
      if (std::regex_search(text, m, re)) {
        // If there are capture groups, return array of groups
        if (m.size() > 1) {
          std::vector<Value> groups;
          for (size_t i = 1; i < m.size(); ++i) {
            groups.push_back(makeString(vm, m[i].str()));
          }
          return makeArray(vm, groups);
        }
        // Otherwise return match index
        return Value::makeInt(static_cast<int64_t>(m.position(0)));
      }
    } catch (const std::regex_error&) {
      // Fall back to plain string find
      size_t pos = text.find(pattern);
      if (pos != std::string::npos) return Value::makeInt(static_cast<int64_t>(pos));
    }
    return Value::makeNull();
  });

    regProtoVar("slice", [&vm](const std::vector<Value>& args) {
    if (args.empty()) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    if (s.empty()) { auto ref = vm.getHeap().allocateString(""); return Value::makeStringId(ref.id); }

    int64_t sz = static_cast<int64_t>(s.size());

    // Check which args are specified
    bool start_specified = args.size() > 1 && !args[1].isNull();
    bool end_specified = args.size() > 2 && !args[2].isNull();
    bool step_specified = args.size() > 3 && !args[3].isNull();

    // Parse step first (affects defaults for start/end)
    int64_t step = 1;
    if (step_specified) {
      step = args[3].isInt() ? args[3].asInt() : 1;
      if (step == 0) step = 1;
    }

    // Parse start with proper defaults
    int64_t start;
    if (start_specified) {
      start = args[1].isInt() ? args[1].asInt() : 0;
      if (start < 0) start = sz + start;
      if (start < 0) start = 0;
      if (start > sz) start = sz;
    } else {
      start = (step > 0) ? 0 : sz - 1;
    }

    // Parse end with proper defaults
    int64_t end;
    if (end_specified) {
      end = args[2].isInt() ? args[2].asInt() : sz;
      if (end < 0) end = sz + end;
      if (end < -1) end = -1;
      if (end > sz) end = sz;
    } else {
      end = (step > 0) ? sz : -1;
    }

    // Check bounds
    if (step > 0 && start >= end) { auto ref = vm.getHeap().allocateString(""); return Value::makeStringId(ref.id); }
    if (step < 0 && start <= end) { auto ref = vm.getHeap().allocateString(""); return Value::makeStringId(ref.id); }

    std::string result;
    if (step > 0) {
      for (int64_t i = start; i < end; i += step) {
        result += s[static_cast<size_t>(i)];
      }
    } else {
      for (int64_t i = start; i > end; i += step) {
        result += s[static_cast<size_t>(i)];
      }
    }
    auto ref = vm.getHeap().allocateString(std::move(result));
    return Value::makeStringId(ref.id);
  });

  // substr alias for sub
  regProtoVar("substr", [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    int64_t start = args[1].isInt() ? args[1].asInt() : 0;
    if (start < 0) start = std::max(static_cast<int64_t>(0), static_cast<int64_t>(s.size()) + start);
    int64_t len = (args.size() > 2 && args[2].isInt()) ? args[2].asInt() : static_cast<int64_t>(s.size()) - start;
    if (static_cast<size_t>(start) >= s.size()) {
      auto ref = vm.getHeap().allocateString("");
      return Value::makeStringId(ref.id);
    }
    if (len < 0) len = 0;
    if (static_cast<size_t>(start + len) > s.size()) len = s.size() - start;
    auto ref = vm.getHeap().allocateString(s.substr(static_cast<size_t>(start), static_cast<size_t>(len)));
    return Value::makeStringId(ref.id);
  });

  // concat: "hello".concat(" world") -> "hello world"
  regProto("concat", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    std::string other = extractStringArg(vm, args, 1, "");
    auto ref = vm.getHeap().allocateString(s + other);
    return Value::makeStringId(ref.id);
  });

    // reversed: "hello".reversed() -> "olleh"
    regProto("reversed", 1, [&vm](const std::vector<Value>& args) {
        if (args.empty()) return Value::makeNull();
        std::string s = extractString(vm, args[0]);
        std::reverse(s.begin(), s.end());
        auto ref = vm.getHeap().allocateString(std::move(s));
        return Value::makeStringId(ref.id);
    });

    // map: "ab".map((c) => c) -> ["a", "b"]
    regProto("map", 2, [&vm](const std::vector<Value>& args) {
        if (args.size() < 2) return Value::makeNull();
        std::string s = extractString(vm, args[0]);
        Value fn = args[1];
        std::vector<Value> result;
        result.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            auto ch = makeString(vm, std::string(1, s[i]));
            Value mapped = vm.callFunction(fn, {ch});
            result.push_back(mapped);
        }
        return makeArray(vm, result);
    });

    // filter: "hello".filter((c) => c != "l") -> "heo"
    regProto("filter", 2, [&vm](const std::vector<Value>& args) {
        if (args.size() < 2) return Value::makeNull();
        std::string s = extractString(vm, args[0]);
        Value fn = args[1];
        std::string result;
        for (size_t i = 0; i < s.size(); ++i) {
            auto ch = makeString(vm, std::string(1, s[i]));
            Value test = vm.callFunction(fn, {ch});
            if (vm.toBoolPublic(test)) result += s[i];
        }
        return makeString(vm, std::move(result));
    });

    // each: "abc".each((c) => ...) -> null (side effects)
    regProto("each", 2, [&vm](const std::vector<Value>& args) {
        if (args.size() < 2) return Value::makeNull();
        std::string s = extractString(vm, args[0]);
        Value fn = args[1];
        for (size_t i = 0; i < s.size(); ++i) {
            auto ch = makeString(vm, std::string(1, s[i]));
            vm.callFunction(fn, {ch});
        }
        return Value::makeNull();
    });

  // format: printf-style string formatting
  // Positional: "%s is %d".format("Alice", 30)
  // Named: "%(name)s".format({name: "Alice"})
  // Supports: %s %d %f %x %X %o %e %E %g %G %c %%
  // Width: %5d, %-5d, %05d
  // Precision: %.2f
  regProtoVar("format", [&vm](const std::vector<Value>& args) {
    if (args.empty()) return Value::makeNull();
    std::string fmt = extractString(vm, args[0]);
    std::string result;
    result.reserve(fmt.size() * 2);

    // Check if last arg is a named args object (marked with __kwargs)
    [[maybe_unused]] bool hasNamedArgs = false;
    GCHeap::ObjectEntry* namedArgs = nullptr;
    if (args.size() > 1 && args.back().isObjectId()) {
        namedArgs = vm.getHeap().object(args.back().asObjectId());
        if (namedArgs && namedArgs->find("__kwargs") != namedArgs->end()) {
            hasNamedArgs = true;
        }
    }

    size_t posIdx = 1; // Positional arg index (starts at 1, 0 is format string)
    size_t i = 0;
    while (i < fmt.size()) {
      if (fmt[i] == '%' && i + 1 < fmt.size()) {
        i++; // skip '%'

        // Check for %% (literal %)
        if (fmt[i] == '%') {
          result += '%';
          i++;
          continue;
        }

        // Parse format specifier
        bool leftAlign = false;
        bool zeroPad = false;
        int width = -1;
        int precision = -1;
        std::string namedKey;

        // Check for named key: %(name)s
        if (fmt[i] == '(') {
          size_t closeParen = fmt.find(')', i);
          if (closeParen != std::string::npos) {
            namedKey = fmt.substr(i + 1, closeParen - i - 1);
            i = closeParen + 1;
          }
        }

        // Flags
        while (i < fmt.size()) {
          if (fmt[i] == '-') { leftAlign = true; i++; }
          else if (fmt[i] == '0') { zeroPad = true; i++; }
          else if (fmt[i] == '+') { i++; } // skip sign flag for now
          else if (fmt[i] == ' ') { i++; } // skip space flag
          else break;
        }

        // Width
        if (i < fmt.size() && std::isdigit(fmt[i])) {
          width = 0;
          while (i < fmt.size() && std::isdigit(fmt[i])) {
            width = width * 10 + (fmt[i] - '0');
            i++;
          }
          // Precision
          if (i < fmt.size() && fmt[i] == '.') {
            i++;
            precision = 0;
            while (i < fmt.size() && std::isdigit(fmt[i])) {
              precision = precision * 10 + (fmt[i] - '0');
              i++;
            }
          }
        } else if (i < fmt.size() && fmt[i] == '.') {
          // Precision without width: %.2f
          i++;
          precision = 0;
          while (i < fmt.size() && std::isdigit(fmt[i])) {
            precision = precision * 10 + (fmt[i] - '0');
            i++;
          }
        }

        // Type specifier
        if (i >= fmt.size()) {
          result += '%';
          break;
        }
        char type = fmt[i];
        i++;

        // Get the value
        Value val;
        if (!namedKey.empty() && namedArgs) {
          auto* v = namedArgs->get(namedKey);
          val = v ? *v : Value::makeNull();
        } else if (posIdx < args.size()) {
          val = args[posIdx++];
        } else {
          val = Value::makeNull();
        }

        // Format the value
        std::string formatted;
        switch (type) {
          case 's': {
            formatted = vm.toString(val);
            break;
          }
          case 'd':
          case 'i': {
            int64_t num = val.isInt() ? val.asInt() : (val.isDouble() ? static_cast<int64_t>(val.asDouble()) : 0);
            formatted = std::to_string(num);
            break;
          }
          case 'u': {
            int64_t num = val.isInt() ? val.asInt() : (val.isDouble() ? static_cast<int64_t>(val.asDouble()) : 0);
            formatted = std::to_string(static_cast<uint64_t>(num));
            break;
          }
          case 'f':
          case 'F': {
            double num = val.isDouble() ? val.asDouble() : (val.isInt() ? static_cast<double>(val.asInt()) : 0.0);
            if (precision < 0) precision = 6;
            char buf[64];
            snprintf(buf, sizeof(buf), "%.*f", precision, num);
            formatted = buf;
            break;
          }
          case 'e':
          case 'E': {
            double num = val.isDouble() ? val.asDouble() : (val.isInt() ? static_cast<double>(val.asInt()) : 0.0);
            if (precision < 0) precision = 6;
            char buf[64];
            snprintf(buf, sizeof(buf), type == 'e' ? "%.*e" : "%.*E", precision, num);
            formatted = buf;
            break;
          }
          case 'g':
          case 'G': {
            double num = val.isDouble() ? val.asDouble() : (val.isInt() ? static_cast<double>(val.asInt()) : 0.0);
            if (precision < 0) precision = 6;
            char buf[64];
            snprintf(buf, sizeof(buf), type == 'g' ? "%.*g" : "%.*G", precision, num);
            formatted = buf;
            break;
          }
          case 'x':
          case 'X': {
            uint64_t num = val.isInt() ? static_cast<uint64_t>(val.asInt()) : (val.isDouble() ? static_cast<uint64_t>(val.asDouble()) : 0);
            char buf[32];
            snprintf(buf, sizeof(buf), type == 'x' ? "%lx" : "%lX", (unsigned long)num);
            formatted = buf;
            break;
          }
          case 'o': {
            uint64_t num = val.isInt() ? static_cast<uint64_t>(val.asInt()) : (val.isDouble() ? static_cast<uint64_t>(val.asDouble()) : 0);
            if (num == 0) formatted = "0";
            else {
              std::string oct;
              while (num > 0) {
                oct = std::to_string(num % 8) + oct;
                num /= 8;
              }
              formatted = oct;
            }
            break;
          }
          case 'c': {
            int ch = val.isInt() ? static_cast<int>(val.asInt()) : 0;
            formatted = std::string(1, static_cast<char>(ch));
            break;
          }
          default:
            // Unknown specifier, output literally
            result += '%';
            if (!namedKey.empty()) {
              result += "(" + namedKey + ")";
            }
            result += std::string(1, type);
            continue;
        }

        // Apply width and padding
        if (width >= 0 && static_cast<int>(formatted.size()) < width) {
          size_t padLen = width - formatted.size();
          if (leftAlign) {
            formatted.append(padLen, ' ');
          } else {
            char padChar = zeroPad ? '0' : ' ';
            formatted.insert(formatted.begin(), padLen, padChar);
          }
        }

        result += formatted;
      } else {
        result += fmt[i];
        i++;
      }
    }

    return makeString(vm, std::move(result));
  });

  regProto("op_add", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeNull();
    auto result = vm.toString(args[0]) + vm.toString(args[1]);
    return makeString(vm, std::move(result));
  });

  regProto("op_sub", 2, [&vm](const std::vector<Value>& args) {
    if (args.size() < 2) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    std::string pattern = extractStringArg(vm, args, 1, "");
    size_t pos = 0;
    while ((pos = s.find(pattern, pos)) != std::string::npos) {
      s.erase(pos, pattern.size());
    }
    return makeString(vm, std::move(s));
  });

  regProto("replaceAll", 3, [&vm](const std::vector<Value>& args) {
    if (args.size() < 3) return Value::makeNull();
    std::string s = extractString(vm, args[0]);
    std::string pattern = extractStringArg(vm, args, 1, "");
    std::string replacement = extractStringArg(vm, args, 2, "");

    bool isRegex = !pattern.empty() && pattern.front() == '/' && pattern.size() > 2 && pattern.back() == '/';
    if (isRegex) {
      std::string regexPattern = pattern.substr(1, pattern.size() - 2);
      try {
        std::regex re(regexPattern);
        std::string result = std::regex_replace(s, re, replacement, std::regex_constants::format_default);
        return makeString(vm, std::move(result));
      } catch (const std::regex_error&) {
        return Value::makeNull();
      }
    }

    if (pattern.empty()) return makeString(vm, s);
    std::string result;
    size_t pos = 0, prev = 0;
    while ((pos = s.find(pattern, prev)) != std::string::npos) {
      result.append(s, prev, pos - prev);
      result.append(replacement);
      prev = pos + pattern.size();
    }
    result.append(s, prev, std::string::npos);
    return makeString(vm, std::move(result));
  });

}
} // namespace havel::compiler::prototypes
