[<35;6;10M]@tree src
@src/**/*

# 🎯 Havel Language Completion: Step-by-Step TODO

## Phase 1: Core Interpreter (Week 1)

### **Step 1.1: Ensure Interpreter Structure is Fully Implemented**
### **Step 1.2: Implement Value System**

```cpp
// Create: src/havel-lang/runtime/Value.h
class Value {
    enum Type { Number, String, Boolean, Null, Function };
    std::variant<double, std::string, bool, std::nullptr_t> data;

public:
    Value(double n) : data(n) {}
    Value(std::string s) : data(s) {}
    // ... constructors and getters
};
```

### **Step 1.3: Basic Expression Evaluation**
- [ ] Implement `executeExpression` for:
  - [x] NumberLiteral → return Value(number)
  - [x] StringLiteral → return Value(string) 
  - [ ] Identifier → lookup in variables map
  - [ ] BinaryExpression → evaluate left + right, apply operator

### **Step 1.4: Variable System**
- [ ] Implement `LetDeclaration` execution
- [ ] Variable scoping (push/pop scopes)
- [ ] Variable assignment and retrieval

**Deliverable**: Can execute `let x = 5 + 3` and `let name = "hello"`

---

## Phase 2: Control Flow & Functions (Week 2)

### **Step 2.1: If Statements**
- [ ] Implement `executeStatement` for `IfStatement`
- [ ] Boolean expression evaluation
- [ ] Conditional branching logic

### **Step 2.2: Function Calls**
- [ ] Implement `CallExpression` execution
- [ ] Built-in function registry
- [ ] Argument passing and return values

### **Step 2.3: Member Expressions**
- [ ] Implement `MemberExpression` for object.property
- [ ] Object property access
- [ ] Method call support

**Deliverable**: Can execute `if (x > 10) { print("big") }` and `window.maximize()`

---

## Phase 3: Standard Library Integration (Week 3)

### **Step 3.1: Built-in Objects**

```cpp
// Add to Interpreter constructor:
void registerBuiltins() {
    // Window management
    variables["window"] = createWindowObject();

    // File operations
    variables["file"] = createFileObject();

    // Clipboard
    variables["clipboard"] = createClipboardObject();

    // System functions
    registerFunction("print", printFunction);
    registerFunction("wait", waitFunction);
}
```

### **Step 3.2: Window Object**
- [ ] `window.next()` → call WindowManager::NextWindow()
- [ ] `window.maximize()` → call WindowManager::MaximizeWindow() 
- [ ] `window.current().title` → get current window title
- [ ] `window.resize(w, h)` → resize window

### **Step 3.3: File Object**
- [ ] `file.read(path)` → call FileManager::readFile()
- [ ] `file.write(path, content)` → call FileManager::writeFile()
- [ ] `file.glob(pattern)` → call FileManager::glob()
- [ ] `file.exists(path)` → check file existence

### **Step 3.4: System Functions**
- [ ] `print(msg)` → std::cout output
- [ ] `wait(ms)` → thread sleep
- [ ] `run(cmd)` → system() call
- [ ] `key.send(combo)` → simulate keypress

**Deliverable**: Can execute `file.write("test.txt", "hello")` and `window.maximize()`

---

## Phase 4: Hotkey Script Integration (Week 4)

### **Step 4.1: Script Execution in Hotkeys**

```cpp
// Modify HotkeyManager.cpp:
void executeHavelAction(const std::string& script) {
    Interpreter interpreter;
    interpreter.registerBuiltins();

    auto ast = parser.produceAST(script);
    interpreter.execute(*ast);
}
```

### **Step 4.2: Config File Parser Integration**
- [ ] Parse `.havel` config files
- [ ] Extract hotkey bindings with Havel scripts
- [ ] Register hotkeys with script actions

### **Step 4.3: Error Handling & Debugging**
- [ ] Runtime error reporting with line numbers
- [ ] Script validation before execution
- [ ] Debug output for script tracing

**Deliverable**: Working hotkey bindings like `F1 => { window.next(); print("switched") }`

---

## Phase 5: Advanced Features (Week 5)

### **Step 5.1: Loops & Iteration**
- [ ] `for` loop implementation
- [ ] Array/collection iteration
- [ ] `while` loop support

### **Step 5.2: Pipeline Expressions**

```havel
file.glob("*.txt") | file.read | print
```
- [ ] Pipeline operator implementation
- [ ] Data flow between stages
- [ ] Lazy evaluation support

### **Step 5.3: String Interpolation**

```havel
let name = "World"
print("Hello ${name}!")
```

**Deliverable**: Complex automation scripts with loops and pipelines

---

## Phase 6: Production Polish (Week 6)

### **Step 6.1: Performance Optimization**
- [ ] AST caching for repeated scripts
- [ ] Variable lookup optimization
- [ ] Memory management improvements

### **Step 6.2: Better Error Messages**
- [ ] Syntax error reporting with context
- [ ] Runtime error stack traces
- [ ] Helpful error suggestions

### **Step 6.3: Documentation & Examples**
- [ ] API reference documentation
- [ ] Example script collection
- [ ] Tutorial documentation

**Deliverable**: Production-ready Havel language with documentation
