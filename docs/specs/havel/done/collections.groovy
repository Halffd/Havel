1. @->init() super call syntax
currently you have @->method() for super calls. @->init() should work the same way - calls parent constructor

javascript
class Dog {
    fn init(name) {
        @name = name
    }
}

class Poodle extends Dog {
    fn init(name, color) {
        @->init(name)  // calls Dog.init
        @color = color
    }
}
check the slot offset - @name in Poodle.init should use the same offset system you just added

2. @x = x in non-init methods
this is the slot offset issue you've been debugging. @x should always refer to the instance field, not a local variable

the fix you're implementing with local_slot_offset_ = 1 in class methods should handle this. @x compiles to:

cpp
// @x = value
emit(OpCode::LOAD_VAR, 0);  // load 'self' (slot 0)
emit(OpCode::LOAD_CONST, "x");
emit(OpCode::LOAD_VAR, effectiveSlot(x_slot));  // value with offset
emit(OpCode::OBJECT_SET);
3. Prototype methods in stdlib/
current duplication: you have string methods in both VM.cpp (via registerPrototypeMethod) and maybe in StringModule.cpp

clean structure:

text
src/havel-lang/stdlib/
├── prototype/
│   ├── StringPrototype.cpp
│   ├── ListPrototype.cpp
│   ├── ObjectPrototype.cpp
│   ├── NumberPrototype.cpp
│   └── BoolPrototype.cpp
each file registers methods once:

cpp
// StringPrototype.cpp
void registerStringPrototype(VM* vm) {
    vm->registerPrototypeMethod("string", "len", ...);
    vm->registerPrototypeMethod("string", "upper", ...);
    vm->registerPrototypeMethod("string", "lower", ...);
    vm->registerPrototypeMethod("string", "split", ...);
    // no duplicates
}
remove the old StringModule.cpp or keep it for host functions, but prototype methods should be separate

4. More prototype methods
String:
"hello".upper()        // "HELLO
"hello".lower()        // "hello
"hello world".capital() // "Hello World"
"hello world".split(" ") // ["hello", "world"]
"hello".trim()         // "hello
"  hello  ".trim() // "hello
"hello".concat(" world") // "hello world"
"hello".startsWith("he")  // true
"hello".endsWith("lo")    // true
"hello".repeat(3)         // "hellohellohello"
"hello".padStart(10, "*") // "*****hello"
"hello".padEnd(10, "*") // "hello*****"
"hello".left(2) // "he"
"hello".right(2) // "lo"
"hello".substr(1, 3) // "ell"
"hello".has("ell") // true
"hello".includes("ell") // true alias to has
"hello".count("l") // 2
"hello".has("ell", 3) // false
"hello".indexOf("a") // -1
"hello".find("x") // null

// regex stringa:
"hello".find(r"lo$") // 3
"hello".replace(r"[hel]", "x") // "xxxxo"
"hello world".split(r"\s") // ["hello", "world"]
r"(\w+)".match("hello world") // [["hello"], ["world"]]
// slice syntax
"hello"[:2] // "he"
"hello"[-2:] // "lo"
"hello"[-1] // "o"
"hello"[:2] // "he"
"hello"[-2:] // "lo"
"hello"[-1] // "o"
"hello"[1:3] // "el"
// operrators
"he" + "llo" // "hello"
"ha" * 3 // "hahaha"
"hello" - "l" // "heo"
"/usr" / "bin" / "havel" // "/usr/bin/havel"
"~" / "user" / "docs" // "~/user/docs"
#"hello" // 5 (length operator)
"hello".len // 5 (property)

Array:

[1,2,3].slice(1,2)    // [2]
[1,2,3].extend([4,5]) // [1,2,3,4,5]
[1,2,3].indexOf(9)    // -1
[1,2,3].has(2)   // true
[1,2,3].reverse()     // [3,2,1]
[1,2,3].reversed()     // [3,2,1]
[1,2,3].push(4)      // add to end
[1,2,3].pop()         // remove from end
[1,2,3].unshift(0)    // add to front
[1,2,3].shift()       // remove from front
[1,2,3].insert(1, 99) // at index
[1,2,3].delete(99)   // remove first occurrence
[1,2,3].clear()      // []
[1,2,3].clone()      // new copy
[1,2,3].join(", ")    // → string
[1,2,3].find(9)      // null
[1,2,3].filter((x) => x % 2 == 0) // [2]
[1,2,3].reduce((a, b) => a + b, 0) // 6
[1,2,3].map((x) => x * 2) // [2,4,6]
[1,2,3].foreach((x) => print(x)) // 1 2 3
[1,2,3].every((x) => x > 0) // true
[1,2,3].some((x) => x > 2) // true
[1,2,3].count((x) => x == 2) // 1
[1,2,3].groupBy(x => x % 2 == 0 ? "even" : "odd") // {"odd":[1,3], "even":[2]}
[1,2,3].sort() // [1,2,3]
[1,2,3].sort((a, b) => a - b) // [1,2,3]
[1,2,3].sort((a, b) => b - a) // [3,2,1]
[1,2,3].sort((a, b) => a.len() - b.len()) // [1,2,3]
[1,2,3].sort((a, b) => b.len() - a.len()) // [3,2,1]    
[1,2,3].sort((a, b) => a.len() - b.len()) // [1,2,3] 
[1,2,3].sorted() - returns new sorted copy
[1,2,2,3,3,3].unique()  // [1,2,3]


// slice syntax
[1,2,3][:2] // [1,2]
[1,2,3][-2:] // [2,3]
[1,2,3][-1] // 3
Object:

{a:1, b:2}.keys()     // ["a", "b"]
{a:1, b:2}.values()   // [1,2]
{a:1, b:2}.entries()  // [["a",1], ["b",2]]
{a:1, b:2}.has("a")   // true
{a:1, b:2}.sortVal((a, b) => b - a) // sorts by values, result: {b:2, a:1}
{a:1, b:2}.sortKey((a, b) => b.compare(a)) // sorts by keys, result: {b:2, a:1}
{a:1, b:2}.get("a")   // 1 (or null)
{a:1, b:2}.set("c",3) // chainable
{a:1, b:2}.delete("a")// remove key
{a:1, b:2}.merge({c:3}) // combine

5. Sets type with {} syntax
let s = {1, 2, 3}     // Set literal
s.add(4)
s.has(2)               // true
s.delete(2)
s.len                 // 3
s.list()            // [1,3,4]
{1,2,3}.union({3,4,5})     // {1,2,3,4,5}
{1,2,3}.intersection({2,3,4}) // {2,3}
{1,2,3}.difference({2,3})     // {1}
{1,2,3}.isSubsetOf({1,2,3,4}) // true
// Examples:

// 6. Unordered objects with !{} syntax
let u = !{a: 1, b: 2, c: 3}    // Unordered object literal
u.has("a")                     // true
u.keys()                       // ["a", "b", "c"] (order not guaranteed)
u.values()                     // [1, 2, 3]
u.entries()                    // [["a",1], ["b",2], ["c",3]]

// 7. Tuples
let t = (1, "two", true)       // Tuple literal
t[0]                           // 1
t[1]                           // "two"
t.len                          // 3
let [a, b, c] = t              // destructuring


collections - the part of every language that starts simple and ends up with 47 different types

What Havel Has (or will have)
Ordered (insertion order preserved):

Type	Syntax	Mutable	Notes
List	[1, 2, 3]	✓	indexed, duplicates allowed
Tuple	(1, "two", true)	✗	fixed size, heterogeneous
Object	{a: 1, b: 2}	✓	key-value, ordered (like JS)
Set	{1, 2, 3	✓	unique values, insertion order
Unordered (performance, no order guarantee):

Type	Syntax	Mutable	Notes
Unordered Object	!{a: 1, b: 2}	✓	faster key-value, hash order
Collection Methods (common across all)

// Size
coll.len              // number of items
coll.empty()        // true if len == 0

// Iteration
coll.each(fn)         // iterate over items
coll.map(fn)          // transform
coll.filter(fn)       // select
coll.reduce(fn, init) // aggregate

// Conversion
coll.list()        // → List
coll.toSet()          // → Set
coll.object()       // → Object (if key-value)
coll.tuple()
list(coll)
set(coll)
object(col)
tuple(col)
int(x) // integer
num(x) // decimal
str(x) // string

// Query
coll.has(item)        // contains?
coll.find(predicate)  // first matching
coll.indexOf(item)    // position (-1 if not found)
// reverse
[1,2,3].reversed()  // [3,2,1]
"hello".reversed()  // "olleh"
(1,2,3).reversed()  // (3,2,1)

// Havel Core Types Hierarchy
Value Types
├── Class        (reference)
├── Struct       (value)
├── Enum         (tagged union?)
├── Module

├── Collections
│   ├── List
│   ├── Tuple
│   ├── Object
│   └── Set
├── Fn
├── Null
├── Int
├── Num
├── Str
├── Bool

Protocols
├── Iterable
├── Collection
├── Indexable
├── Callable

Then later
// Duck typing - if it walks like a duck...
fn process(iterable) {
    for item in iterable {  // requires .next() or iteration protocol
        print(item)
    }
}

process([1,2,3])     // works
process("hello")     // works (string is iterable)
process({a:1,b:2})   // works (object iterates over values)
You can evolve into:

Trait-driven system
impl Collection for List
impl Collection for Object
impl Iterable for Str

Now everything composes cleanly.

implementation:

cpp
case TokenType::Hash + TokenType::OpenBrace:  // #[key1, key2, key3]
    // Parse set literal
    emit(OpCode::SET_NEW);
    while (at().type != TokenType::CloseBrace) {
        emit(OpCode::DUP);
        compileExpression(parseExpression());
        emit(OpCode::SET_ADD);
        if (at().type == TokenType::Comma) advance();
    }
    break;
Set prototype methods:

cpp
registerPrototypeMethod("set", "add", ...);
registerPrototypeMethod("set", "has", ...);
registerPrototypeMethod("set", "delete", ...);
registerPrototypeMethod("set", "len", ...);
registerPrototypeMethod("set", "list", ...);