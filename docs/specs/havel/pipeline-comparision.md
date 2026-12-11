C++ vs Havel Pipeline Comparison
Token Types
Direction	Tokens	Key ones
C++ only	4	update, BinaryOp, Comment, EOF_TOKEN (naming)
Havel only	3	Sleep, Signal, Group
AST Nodes — Functional Gaps (Havel emitter MISSING these, would crash/skip)
#	Feature
1	Type annotations on declarations
2	loop N {} and loop while cond {}
3	DIVMOD opcode (\% operator)
4	Tuple/Val destructuring (ListPattern)
5	Generator/coroutine flag (is_generator)
6	struct.get/struct.set intrinsics
7	super.methodName (identifier-based)
8	SwitchStatement
9	with alias mutability
10	Provable is optimization
11	ValDeclaration as distinct from LetDeclaration (isConst)
AST Node Name Mismatches
C++ NodeType
FunctionDeclaration
InterpolatedStringExpression
SetExpression
WhenBlockStatement
TryExpression
ShellCommandExpression/Statement
Opcodes — 87 C++ opcodes not used by Havel emitter
Most are intrinsics routed through host function calls (math, string, array, bit, format, time) — performance gap, not correctness. Key missing functional opcodes: DIVMOD, STRUCT_GET/STRUCT_SET, CLASS_GET_FIELD/CLASS_SET_FIELD/CALL_SUPER, ENUM_TAG/ENUM_PAYLOAD/ENUM_MATCH, compound assign opcodes (desugared), SPREAD_CALL, YIELD_RESUME, GO_ASYNC.
Havel-only features not in C++
Havel kind	Notes
ValDeclaration	C++ uses LetDeclaration.isConst flag
QueryExpression	Query comprehensions — no C++ equivalent
ModeDefinition	Mode enter/exit defs — no C++ NodeType
C++ vs Self-Hosted Havel Compiler Pipeline: Detailed Comparison
1. LEXER COMPARISON (TokenType enum vs TID object)
Tokens in BOTH pipelines (matched)
Category	Tokens
Keywords	Let, Val, Const, If, Else, While, Do, Switch, For, In, Loop, Break, Continue, Match, Case, Default, Fn, Op, Return, Ret, Config, Devices, Modes, Pool, Struct, Class, Enum, Trait, Prot, Impl, This, On, Off, When, Mode, Repeat, Identifier, Number, String, RegexString, MultilineString, InterpolatedString, InterpolatedBacktick, Backtick, RegexLiteral, ShellCommand, ShellCommandCapture, Hotkey
Arrows/Assign	Arrow(=>), ReturnType(->), LeftArrow(<-), Assign(=), all compound assigns (+= through >>=)
Operators	Plus, Minus, Multiply, Divide, Modulo, Power(**), Backslash(\), DoubleBackslash(\\), DoubleModulo(%%), BackslashAssign, DoubleModuloAssign, PlusPlus, MinusMinus, Equals, NotEquals, Is, Less, Greater, LessEquals, GreaterEquals, And, Or, Not, Matches, Tilde, True, False, Null
Delimiters	OpenParen, CloseParen, OpenBrace, CloseBrace, BangOpenBrace, Dot, Comma, Semicolon, ColonColon, Colon, Question, QuestionDot, OpenBracket, CloseBracket, DotDot, ShiftRight, Spread, Hash, At, AtAt, SuperArrow
Bitwise	BitwiseAnd, BitwiseXor, BitwiseOr, ShiftLeft, DoubleOpenParen, DoubleCloseParen, Nullish, Length, Pipe, PipeRight, CharLiteral, DotDotEquals, Underscore
Concurrency	Try, Catch, Finally, Throw, Thread, Interval, Timeout, Yield, Go, Sync, Async, Channel, WaitGroup, Wait, Defer, Co
Import	Import, From, As, Use, With, Where, Select
Misc	Del, Dsl, NewLine
Tokens in C++ ONLY (missing from Havel lexer.hv)
Token	Note
BinaryOp	Legacy/generalized binary op token — appears unused in modern C++ parser (subsumed by specific operator tokens)
Comment	C++ lexer produces Comment tokens; Havel lexer skips comments entirely during tokenization
ShellCommand ($ capture syntax)	Both have ShellCommand — actually MATCHED
GlobalScope	Commented out in C++ (// REPLACED by ColonColon for hotkeys) — dead code
Tokens in Havel ONLY (not in C++ Lexer.hpp enum)
Token	Note
Sleep	Havel has sleep keyword in TID (id=49) and KEYWORDS map; C++ has no Sleep/sleep token type — C++ uses SleepStatement AST node but parses : prefix syntax, not a keyword
Signal	Havel has signal keyword (id=59); C++ has no Signal token — C++ uses LetDeclaration.isSignal flag
Group	Havel has group keyword (id=60); C++ has no Group token
EOF (id=153)	Havel explicitly has EOF in TID; C++ uses EOF_TOKEN — effectively the same, just different name. Actually matched semantically
Net token divergence: ~3 tokens in Havel not in C++ (Sleep, Signal, Group), ~2 in C++ not in Havel (BinaryOp dead, Comment skipped). Very close alignment.
2. PARSER / AST COMPARISON (NodeType enum vs ast.hv NODE_TYPES)
Present in BOTH
Node
Program, BlockStatement, ExpressionStatement, NumberLiteral, StringLiteral, BooleanLiteral, NullLiteral, Identifier, BinaryExpression, UnaryExpression, UpdateExpression, CallExpression, MemberExpression, IndexExpression, AssignmentExpression, ArrayLiteral, ObjectLiteral, IfStatement, WhileStatement, ForStatement, ForExpression, LoopStatement, RepeatStatement, BreakStatement, ContinueStatement, FnDeclaration, LambdaExpression, ReturnStatement, LetDeclaration, UseStatement, ImportStatement, HotkeyBinding, BacktickExpression, ShellCommand, RangeExpression, TernaryExpression, SpreadExpression, ThrowStatement, TryStatement, MatchExpression, MatchCase, PipelineExpression, InterpolatedString, RegexLiteral, CharLiteral, ThisExpression, BlockExpression, TupleExpression, AtExpression, AtAtExpression, ConfigBlock, SleepStatement, ErrorNode, StructDeclaration, ClassDeclaration, EnumDeclaration, TraitDeclaration, ProtocolDeclaration, ImplDeclaration, SetLiteral, DeferStatement, WaitExpression, WaitGroupExpression, DoWhileStatement, WhenBlock, WithStatement, DecoratorStatement, GoStatement, GoExpression, WaitStatement, YieldExpression, ChannelExpression, AsyncExpression, AwaitExpression, OnModeStatement, OffModeStatement, OnReloadStatement, OnStartStatement, OnTapStatement, OnComboStatement, OnKeyDownStatement, OnKeyUpStatement, OnMessageStatement, ModesBlock, ModeBlock, ModeDefinition, ConfigSection, InputStatement, MultipleAssignment, QueryExpression, CastExpression, HotkeyLiteral, HotkeyExpression, ArrayPattern, ObjectPattern, ConstructorPattern, OrPattern, WildcardPattern, RangePattern
AST Nodes in C++ ONLY (missing from Havel ast.hv)
Node	Status
Module	C++ has module node; Havel doesn't define it (uses Program for everything)
ShellCommandExpression	C++ separates expression vs statement forms; Havel uses ShellCommand for both
ShellCommandStatement	Same — C++ has separate node; Havel unifies in ShellCommand
ApplicationExpression	Curried function application — no Havel equivalent
PatternLiteral	C++ match pattern; Havel uses MatchCase + individual pattern nodes
GuardExpression	C++ guard in match; Havel uses MatchCase.guard field
WhenModeExpression	C++ has separate WhenModeExpression; Havel uses WhenBlock
ConditionalHotkey	C++ has dedicated node; Havel emits it in emitter (line 2504) but doesn't define in NODE_TYPES — uses WhenBlock internally for this
WhenBlockStatement	C++ name for when block; Havel uses WhenBlock (effectively same)
WhenStatement	Reactive signal trigger — no Havel AST node
ListExpression	C++ alias; Havel uses ArrayLiteral only
RecordExpression	C++ record expr; no Havel equivalent
MapExpression	#{key: val} — no Havel equivalent
SetExpression	C++ has SetExpression; Havel uses SetLiteral
CollectionExpression	Mixed positional+keyed — no Havel equivalent
ListPattern	C++ list pattern; Havel uses ArrayPattern
TuplePattern	C++ tuple pattern; Havel doesn't define (uses ArrayPattern)
RecordPattern	C++ record pattern; Havel doesn't define (uses ObjectPattern)
SpreadPattern	C++ spread in pattern; Havel uses ..rest in ArrayPattern.rest
AtomLiteral	:ok/:error atoms — no Havel equivalent
FunctionDeclaration	C++ uses this name; Havel uses FnDeclaration — naming difference only
FunctionParameter	C++ dedicated node; Havel represents params as plain objects
TypeDeclaration	Type alias — no Havel equivalent
UnionType	C++ union type; no Havel equivalent
TypeAnnotation	C++ type annotation node; no Havel equivalent (Havel has :Type on params but stored as string field)
GenericTypeRef	List(Int) — no Havel equivalent
StructDefinition	C++ separates definition; Havel embeds in StructDeclaration
StructFieldDef	C++ field with type; Havel uses string list
StructMethodDef	C++ method node; Havel embeds in declaration
ClassDefinition	Same as struct — C++ separates
ClassFieldDef	Same as struct — C++ separates
ClassMethodDef	Same — C++ separates
EnumDefinition	C++ separates definition from declaration
EnumVariantDef	C++ variant with payload type; Havel embeds in EnumDeclaration
TraitMethod	C++ dedicated node; Havel embeds in declaration
PartialApplication	add(5, _) — no Havel equivalent
Composition	f >> g — no Havel equivalent
DoExpression	Monadic do-notation — no Havel equivalent
BindExpression	>>= operator — no Havel equivalent
TryExpression	C++ has separate TryExpression vs TryStatement; Havel emitter handles both but AST only has TryStatement (emitter dispatches to emitTryExpr for TryExpression kind)
LazyExpression	lazy { ... } — no Havel equivalent
ForceExpression	force lazy_value — no Havel equivalent
ThreadExpression	C++ thread { ... } expression; Havel models as FnDeclaration.isThread flag
IntervalExpression	C++ separate node; Havel models as FnDeclaration.isInterval flag
UpdateBlockExpression	C++ separate node; Havel emitter handles UpdateBlockExpression kind but it's NOT in NODE_TYPES
TimeoutExpression	C++ separate node; Havel models as FnDeclaration.isTimeout flag
ValDeclaration	Havel has this in NODE_TYPES; C++ uses LetDeclaration with mutability flag — Havel only
GetInputExpression	C++ < source expression; Havel emitter handles it (line 1696) but NOT in NODE_TYPES
SwitchStatement	C++ has it; Havel emitter handles it (line 2885) but NOT in NODE_TYPES
SwitchCase	C++ has it; no Havel equivalent
UnknownNode	C++ fallback; Havel uses ErrorNode
MatchCase	Both have this
DevicesBlock	C++ has it; Havel emitter handles it (line 2549) but NOT in NODE_TYPES
ModeDefinition	Havel HAS it (in NODE_TYPES); C++ also has it via ModeDefinition struct
AST Nodes in Havel ONLY (not in C++ NodeType enum)
Node	Note
ValDeclaration	Immutable binding; C++ uses LetDeclaration with immutability flag
CompoundAssignment	Havel splits compound assign from AssignmentExpression; C++ uses BinaryExpression with compound operators
ObjectField	Havel separates key-value pairs; C++ embeds in ObjectLiteral
SwapStatement	Not found — my mistake, this isn't in Havel either
WaitStatement (polling loop)	Havel WaitStatement = polling loop (line 2772); C++ WaitStatement = w condition instruction — different semantics, same name
3. BYTECODE OPCODE COMPARISON
Opcodes emitted by Havel emitter.hv
From reading all bc.emit(...) calls:
LOAD_CONST, LOAD_GLOBAL, STORE_GLOBAL, STORE_IMMUT_GLOBAL, LOAD_VAR, STORE_VAR,
STORE_IMMUT_VAR, LOAD_UPVALUE, STORE_UPVALUE, PUSH_NULL, POP, DUP, SWAP,
ADD, SUB, MUL, DIV, MOD, POW, INT_DIV, REMAINDER,
EQ, NEQ, LT, GT, LTE, GTE, IS, NOT, NEGATE, LENGTH, BIT_NOT,
BIT_AND, BIT_OR, BIT_XOR, BIT_LSH, BIT_RSH,
IS_NULL, JUMP, JUMP_IF_FALSE, JUMP_IF_TRUE, JUMP_IF_NULL,
CALL, TAIL_CALL, CALL_METHOD, RETURN, CLOSURE,
INCLOCAL, DECLOCAL, INCLOCAL_POST, DECLOCAL_POST,
TRY_ENTER, TRY_EXIT, LOAD_EXCEPTION, THROW,
ARRAY_NEW, ARRAY_GET, ARRAY_SET, ARRAY_DEL, ARRAY_PUSH, ARRAY_LEN, ARRAY_FREEZE, ARRAY_POP, ARRAY_HAS, ARRAY_FIND, ARRAY_MAP, ARRAY_FILTER, ARRAY_REDUCE, ARRAY_FOREACH,
SET_NEW, SET_SET, SET_DEL,
OBJECT_NEW, OBJECT_NEW_UNSORTED, OBJECT_GET, OBJECT_SET, OBJECT_DELETE, OBJECT_GET_RAW, OBJECT_KEYS, OBJECT_VALUES, OBJECT_ENTRIES, OBJECT_HAS,
OBJECT_FREEZE, OBJECT_SEAL, OBJECT_IS_FROZEN, OBJECT_IS_SEALED, OBJECT_SIZE, OBJECT_ASSIGN,
RANGE_NEW, RANGE_STEP_NEW,
ENUM_NEW, ENUM_TAG, ENUM_PAYLOAD, ENUM_MATCH,
SPREAD, STRING_CONCAT, STRING_PROMOTE,
TO_INT, TO_FLOAT, TO_STRING, TO_BOOL, TYPE_OF,
IMPORT, IMPORT_WILDCARD,
CLASS_NEW, CLASS_GET_FIELD, CLASS_SET_FIELD, LOAD_CLASS_PROTO, CALL_SUPER,
STRUCT_NEW, STRUCT_GET, STRUCT_SET,
PROT_CHECK, PROT_CAST,
THREAD_SPAWN, THREAD_JOIN, THREAD_SEND, THREAD_RECEIVE,
INTERVAL_START, INTERVAL_STOP, TIMEOUT_START, TIMEOUT_CANCEL,
YIELD, YIELD_RESUME, GO_ASYNC, FIBER_AWAIT, FIBER_SLEEP,
CHANNEL_NEW, CHANNEL_SEND, CHANNEL_RECEIVE, CHANNEL_CLOSE,
DEFER_PUSH, WAITGROUP_NEW, WAITGROUP_ADD, WAITGROUP_DONE, WAITGROUP_WAIT,
BEGIN_MODULE, END_MODULE,
STRING_LEN, STRING_UPPER, STRING_LOWER, STRING_TRIM, STRING_SUB, STRING_FIND, STRING_HAS, STRING_STARTS, STRING_ENDS, STRING_SPLIT, STRING_REPLACE,
STRING_REVERSE, STRING_REPEAT, STRING_TRIM_START, STRING_TRIM_END, STRING_INCLUDES, STRING_PAD_START, STRING_PAD_END,
ITER_NEW, ITER_NEXT,
PRINT, DEBUG,
BIT_POPCOUNT, BIT_CTZ, BIT_CLZ, BIT_BSWAP, BIT_ROTL, BIT_ROTR,
TIME_NOW, FORMAT_HEX, FORMAT_UNHEX, FORMAT_BASE64_ENCODE, FORMAT_BASE64_DECODE,
NOP,
MATH_SIN, MATH_COS, MATH_TAN, MATH_ASIN, MATH_ACOS, MATH_ATAN, MATH_ATAN2,
MATH_SINH, MATH_COSH, MATH_TANH, MATH_SQRT, MATH_LOG, MATH_LOG2, MATH_LOG10, MATH_EXP,
MATH_CEIL, MATH_FLOOR, MATH_ROUND, MATH_ABS
Opcodes in C++ BytecodeIR.hpp but NOT emitted by Havel emitter.hv
Opcode	Status
STORE_IMMUT_VAR	Actually used — emitted for ValDeclaration (line 2153, 2184, 2197)
SWAP	Defined in C++ IR; not explicitly emitted by Havel (C++ optimizer may use it)
DIVMOD	Defined in C++ IR; Havel uses DoubleBackslash → INT_DIV only (emits "INT_DIV" for \\), but \\\\ also maps to "INT_DIV" — DIVMOD opcode never emitted by Havel
SHIFT_LEFT_ASSIGN through SHIFT_RIGHT_ASSIGN	Defined as compound assign opcodes in C++ IR; Havel emitter uses desugared load+op+store instead
ADD_ASSIGN through POW_ASSIGN	C++ has dedicated compound assign opcodes; Havel always uses desugared form with in-place method fallback
BITWISE_AND_ASSIGN through SHIFT_RIGHT_ASSIGN	Same — C++ has them; Havel desugars
AS_TYPE	C++ has type cast opcode; Havel uses PROT_CAST instead
SPREAD_CALL	C++ has separate spread-in-call opcode; Havel uses SPREAD + manual loop
DEBUG	C++ IR defines it; Havel doesn't emit
Opcodes emitted by Havel but NOT in C++ IR enum
None — all opcodes emitted by Havel exist in the C++ BytecodeIR.hpp enum. The Havel emitter targets the same VM opcode set.
4. FEATURE COVERAGE COMPARISON
Feature	C++ Pipeline	Havel Pipeline
Classes	✅ Full (CLASS_NEW, CLASS_GET_FIELD, CLASS_SET_FIELD, CALL_SUPER, LOAD_CLASS_PROTO)	✅ Has class declaration + emitter with class.new(), OBJECT_GET/SET
Structs	✅ Full (STRUCT_NEW, STRUCT_GET, STRUCT_SET)	✅ Has struct declaration + struct.new host fn
Enums	✅ Full (ENUM_NEW, ENUM_TAG, ENUM_PAYLOAD, ENUM_MATCH)	✅ Has enum declaration in AST
Traits	✅ Full with TraitMethod nodes	✅ Has TraitDeclaration + prot.register host fn
Protocols	✅ Full with PROT_CHECK, PROT_CAST	✅ Has ProtocolDeclaration + PROT_CHECK, PROT_CAST
Impl blocks	✅ Full with dedicated node	✅ Has ImplDeclaration + emitImplDeclaration
Pattern matching	✅ Full (match, case, guards, patterns)	✅ Full (match, case, guards, ArrayPattern, ObjectPattern, ConstructorPattern, OrPattern, WildcardPattern, RangePattern)
Coroutines	✅ ThreadExpression, GoStatement/Expression, ChannelExpression, YieldExpression, WaitExpression	✅ go, channel, yield, wait, async, await
Threads	✅ THREAD_SPAWN, THREAD_JOIN, THREAD_SEND, THREAD_RECEIVE	✅ go { ... }, thread.spawn host fn
Channels	✅ CHANNEL_NEW, CHANNEL_SEND, CHANNEL_RECEIVE, CHANNEL_CLOSE	✅ channel() + channel.new host fn
Hotkeys	✅ Full with HotkeyBinding, HotkeyExpression, ConditionalHotkey, mode/policy	✅ Full with HotkeyBinding, HotkeyExpression, WhenBlock, mode/policy
For-in loops	✅ Full with ITER_NEW/ITER_NEXT	✅ Full with ITER_NEW/ITER_NEXT
String interpolation	✅ InterpolatedStringExpression with segments	✅ InterpolatedString with parts
Regex	✅ RegexLiteral, RegexString, ~ operator	✅ RegexLiteral, RegexString, ~ operator
Pipe operator	✅ PipelineExpression with `	>`
Null coalescing	✅ ?? with JUMP_IF_NULL	✅ ?? with JUMP_IF_NULL
Ternary	✅ TernaryExpression	✅ TernaryExpression
Do-while	✅ DoWhileStatement	✅ DoWhileStatement
Switch	✅ SwitchStatement, SwitchCase	✅ Emitter handles SwitchStatement
Try/catch/finally	✅ Full	✅ Full (TRY_ENTER, TRY_EXIT, LOAD_EXCEPTION)
Decorators	✅ DecoratorStatement	✅ DecoratorStatement + emitDecoratorStatement
With/as	✅ WithStatement	✅ WithStatement
del	✅ DelStatement	✅ DelStatement + emitDel (array, object, identifier)
Defer	✅ DeferStatement + DEFER_PUSH	✅ DeferStatement + DEFER_PUSH
WaitGroup	✅ WAITGROUP_NEW/ADD/DONE/WAIT	✅ WaitGroupExpression + WAITGROUP_NEW
Sleep	✅ SleepStatement (: prefix syntax)	✅ SleepStatement (sleep keyword) + FIBER_SLEEP
Tail call optimization	✅ TAIL_CALL opcode	✅ TAIL_CALL + RETURN emitted in tail position
Increment/decrement	✅ INCLOCAL, DECLOCAL, INCLOCAL_POST, DECLOCAL_POST	✅ Same opcodes for locals, desugared for non-locals
Type annotations	✅ TypeAnnotation, GenericTypeRef	❌ Only stored as string fields on FnDeclaration params
Atom literals	✅ AtomLiteral (:ok)	❌ Not supported
Partial application	✅ PartialApplication node	❌ Not supported
Function composition	✅ Composition node	❌ Not supported
Do-notation (monadic)	✅ DoExpression, BindExpression	❌ Not supported
Lazy evaluation	✅ LazyExpression, ForceExpression	❌ Not supported
Map/Record literals	✅ MapExpression, RecordExpression	❌ Not supported
Collection literals	✅ CollectionExpression (mixed positional+keyed)	❌ Not supported
Module system	✅ Module node (split from Program)	✅ BEGIN_MODULE, END_MODULE + Use/Import
Constant folding	✅ In ByteCompiler	✅ In emitter (string concat, number arithmetic)
In-place operators	❌ Uses dedicated ADD_ASSIGN etc. opcodes	✅ Tries in-place method dispatch (op_iadd etc.) with fallback
Compound assignment	✅ Dedicated opcodes (ADD_ASSIGN..SHIFT_RIGHT_ASSIGN)	✅ Desugared load+op+store with in-place fallback
5. KEY ARCHITECTURAL DIVERGENCES
5a. Parser Architecture
- C++: Recursive descent with switch on TokenType for precedence
- Havel: Pratt parser (top-down operator precedence) with BP_TABLE lookup
- Both produce the same AST shape but via different algorithms
5b. Compound Assignment Strategy
- C++: Dedicated opcodes (ADD_ASSIGN, SUB_ASSIGN, etc.) — 14 opcodes
- Havel: Desugared load + op + store, with in-place method protocol (tries op_iadd etc. first, falls back to desugared form)
- Havel's approach is more flexible (supports operator overloading via methods) but generates more bytecode
5c. Class/Struct Dispatch
- C++: Dedicated opcodes CLASS_NEW, CLASS_GET_FIELD, CLASS_SET_FIELD, STRUCT_NEW, STRUCT_GET, STRUCT_SET
- Havel: Host function dispatch (class.new, struct.new) + generic OBJECT_GET/OBJECT_SET
- Havel's approach works but doesn't allow VM-level optimizations
5d. Concurrency Dispatch
- C++: Direct opcodes THREAD_SPAWN, THREAD_JOIN, CHANNEL_NEW, etc.
- Havel: Mostly host function dispatch (thread.spawn, thread_spawn, channel.new, interval.start, timeout.start)
- Havel still emits FIBER_AWAIT, FIBER_SLEEP, YIELD, DEFER_PUSH, WAITGROUP_NEW as direct opcodes
5e. Type System Nodes
- C++: Rich type system AST (TypeAnnotation, GenericTypeRef, UnionType, TypeDeclaration)
- Havel: Type annotations stored as string fields only — no type-checking AST
5f. Advanced FP Features
- C++: Partial application, function composition, do-notation, lazy evaluation, atom literals
- Havel: None of these — pure bootstrap features not yet ported
5g. Scope Resolution
- C++: LexicalResolver in src/havel-lang/compiler/semantic/LexicalResolver.hpp
- Havel: scope.hv — manual scope chain with upvalue tracking, transitive capture
- Both implement same semantics; different code organizations
SUMMARY TABLE
Dimension	C++ Pipeline
Token types	~110
AST node types	~100
Opcodes defined	~135
Compound assign	14 dedicated opcodes
Class/Struct ops	Dedicated opcodes
Concurrency ops	Direct opcodes
Type system	Full type annotation AST
FP features	Partial application, composition, do-notation, lazy
Constant folding	Yes
TCO	Yes
Pattern matching	Full
Bottom line: Token-level and opcode-level alignment is very tight. The main gaps are:
1. ~30 AST nodes in C++ not in Havel (mostly type system + advanced FP)
2. Compound assignment & class/struct architecture differs (dedicated opcodes vs desugared/host-fn)
3. Concurrency dispatch differs (some host fn vs direct opcode)
4. Havel adds in-place operator protocol and nil-pass-through pipe chains not in C++ pipeline
⚙Todo update failed
Report complete. All pipeline components compared with specific divergences identified across all 4 dimensions requested.
C++ TokenType enum values (lines 41-198 of Lexer.hpp):
Let, Val, Const, If, Else, While, Do, Switch, For, In, Loop, Break, Continue, Match, Case, Default, Fn, Op, Return, Ret, Config, Devices, Modes, Pool, Struct, Class, Enum, Trait, Prot, Impl, This, On, Off, When, Mode, Repeat, Identifier, Number, String, RegexString, MultilineString, InterpolatedString, InterpolatedBacktick, Backtick, RegexLiteral, ShellCommand, ShellCommandCapture, Hotkey, Arrow, ReturnType, BinaryOp, OpenParen, CloseParen, OpenBrace, CloseBrace, BangOpenBrace, Dot, Comma, Semicolon, Plus, Minus, Multiply, Divide, Modulo, Power, Backslash, DoubleBackslash, DoubleModulo, BackslashAssign, DoubleModuloAssign, PlusPlus, MinusMinus, Equals, NotEquals, Is, Less, Greater, LessEquals, GreaterEquals, And, Or, Not, Matches, Tilde, True, False, Null, Assign, PlusAssign, MinusAssign, MultiplyAssign, DivideAssign, ModuloAssign, PowerAssign, BitwiseAndAssign, BitwiseOrAssign, BitwiseXorAssign, ShiftLeftAssign, ShiftRightAssign, Nullish, Length, Pipe, PipeRight, Comment, NewLine, Import, From, As, Use, With, Where, Select, ColonColon, Colon, Question, QuestionDot, OpenBracket, CloseBracket, DotDot, ShiftRight, Spread, Hash, At, AtAt, SuperArrow, Underscore, CharLiteral, DotDotEquals, Try, Catch, Finally, Throw, Thread, Interval, Update, Timeout, Yield, Go, Sync, Async, Channel, WaitGroup, Wait, Defer, Co, Dsl, Del, DoubleOpenParen, DoubleCloseParen, BitwiseAnd, BitwiseXor, BitwiseOr, ShiftLeft, LeftArrow, EOF_TOKEN
Havel TID keys (lines 8-47 of lexer.hv):
Identifier, Number, String, RegexString, MultilineString, InterpolatedString, Backtick, InterpolatedBacktick, RegexLiteral, Hotkey, True, False, Null, Let, Val, Const, If, Else, While, Do, Switch, For, In, Loop, Break, Continue, Match, Case, Default, Fn, Op, Return, Ret, Struct, Class, Enum, Trait, Prot, Impl, This, Try, Catch, Finally, Throw, Thread, Interval, Timeout, Yield, Sleep, Go, Sync, Async, Channel, Co, Config, Devices, Modes, Pool, Signal, Group, On, Off, When, Mode, Repeat, Dsl, Del, Import, From, As, Use, With, Where, Select, And, Or, Not, Is, Matches, WaitGroup, Wait, Defer, ShellCommand, ShellCommandCapture, OpenParen, CloseParen, OpenBrace, CloseBrace, BangOpenBrace, OpenBracket, CloseBracket, Dot, Comma, Semicolon, Colon, ColonColon, Underscore, DotDot, DotDotEquals, Spread, Plus, Minus, Multiply, Divide, Modulo, Power, Backslash, DoubleBackslash, DoubleModulo, BackslashAssign, DoubleModuloAssign, PlusPlus, MinusMinus, Equals, NotEquals, Less, Greater, LessEquals, GreaterEquals, Arrow, ReturnType, LeftArrow, Assign, PlusAssign, MinusAssign, MultiplyAssign, DivideAssign, ModuloAssign, PowerAssign, BitwiseAnd, BitwiseOr, BitwiseXor, ShiftLeft, ShiftRight, BitwiseAndAssign, BitwiseOrAssign, BitwiseXorAssign, ShiftLeftAssign, ShiftRightAssign, DoubleOpenParen, DoubleCloseParen, Nullish, Question, QuestionDot, Tilde, At, AtAt, SuperArrow, Pipe, PipeRight, Length, NewLine, EOF, CharLiteral, Hash
In C++ lexer but NOT in Havel TID:
1. Update — TokenType::Update (line 178, "update" keyword)
2. Comment — TokenType::Comment (line 147)
3. EOF_TOKEN — TokenType::EOF_TOKEN (line 198; Havel has EOF instead)
4. BinaryOp — TokenType::BinaryOp (line 93)
In Havel TID but NOT in C++ lexer:
1. Sleep — TID 49 (keyword "sleep")
2. Signal — TID 59 (keyword "signal")
3. Group — TID 60 (keyword "group")
Summary
Direction	Token	Notes
C++ only	Update	C++ has update keyword at line 178; absent from Havel TID/KEYWORDS
C++ only	BinaryOp	Synthetic/op-only token in C++ enum (line 93); no Havel equivalent
C++ only	Comment	C++ has comment token (line 147); Havel skips comments entirely, never emits a token
C++ only	EOF_TOKEN	C++ naming (line 198); Havel uses EOF instead (TID 153) — same concept, different name
Havel only	Sleep	TID 49, keyword "sleep" — no C++ TokenType::Sleep
Havel only	Signal	TID 59, keyword "signal" — no C++ TokenType::Signal
Havel only	Group	TID 60, keyword "group" — no C++ TokenType::Group
The EOF/EOF_TOKEN naming split is cosmetic (same semantic role). The real discrepancies: C++ has Update, BinaryOp, Comment that Havel lacks; Havel has Sleep, Signal, Group keywords that C++ lacks.
Full C++ NodeType Enum (AST.h, lines 43-217)
Program, Module, ImportStatement, UseStatement, WithStatement, HotkeyBinding, HotkeyExpression, PipelineExpression, BinaryExpression, UnaryExpression, UpdateExpression, CallExpression, MemberExpression, LambdaExpression, ApplicationExpression, ThisExpression, InputStatement, GetInputExpression, SleepStatement, WaitStatement, BacktickExpression, ShellCommandExpression, ShellCommandStatement, RepeatStatement, AsyncExpression, AwaitExpression, MatchExpression, PatternLiteral, GuardExpression, BlockStatement, BlockExpression, IfStatement, IfExpression, TernaryExpression, RangeExpression, AssignmentExpression, MultipleAssignment, CastExpression, ReturnStatement, WhileStatement, ForExpression, ForStatement, LoopStatement, DoWhileStatement, SwitchStatement, SwitchCase, BreakStatement, ContinueStatement, OnModeStatement, OffModeStatement, OnReloadStatement, OnStartStatement, OnMessageStatement, OnKeyDownStatement, OnKeyUpStatement, OnTapStatement, OnComboStatement, WhenModeExpression, ConditionalHotkey, WhenBlockStatement, WhenStatement, ListExpression, ArrayLiteral, ObjectLiteral, SpreadExpression, ConfigBlock, DevicesBlock, ModesBlock, ModeBlock, ConfigSection, IndexExpression, AtExpression, AtAtExpression, TupleExpression, RecordExpression, MapExpression, SetExpression, CollectionExpression, ListPattern, TuplePattern, RecordPattern, ObjectPattern, ArrayPattern, OrPattern, WildcardPattern, SpreadPattern, ConstructorPattern, StringLiteral, CharLiteral, RangePattern, InterpolatedStringExpression, NumberLiteral, BooleanLiteral, NullLiteral, AtomLiteral, Identifier, HotkeyLiteral, ExpressionStatement, LetDeclaration, FunctionDeclaration, FunctionParameter, DecoratorStatement, TypeDeclaration, UnionType, TypeAnnotation, GenericTypeRef, StructDeclaration, StructDefinition, StructFieldDef, StructMethodDef, ClassDeclaration, ClassDefinition, ClassFieldDef, ClassMethodDef, EnumDeclaration, EnumDefinition, EnumVariantDef, TraitDeclaration, TraitMethod, ProtocolDeclaration, ImplDeclaration, PartialApplication, Composition, DoExpression, BindExpression, TryExpression, ThrowStatement, DelStatement, LazyExpression, ForceExpression, ThreadExpression, IntervalExpression, UpdateBlockExpression, TimeoutExpression, YieldExpression, GoStatement, GoExpression, ChannelExpression, WaitGroupExpression, WaitExpression, DeferStatement, ErrorNode, UnknownNode
Full Havel ast.hv NODE_TYPES (lines 11-113)
Program, BlockStatement, ExpressionStatement, NumberLiteral, StringLiteral, BooleanLiteral, NullLiteral, Identifier, BinaryExpression, UnaryExpression, CallExpression, MemberExpression, IndexExpression, AssignmentExpression, CompoundAssignment, UpdateExpression, ArrayLiteral, ObjectLiteral, ObjectField, IfStatement, WhileStatement, ForStatement, ForExpression, LoopStatement, RepeatStatement, BreakStatement, ContinueStatement, FnDeclaration, ReturnStatement, LetDeclaration, ValDeclaration, UseStatement, ImportStatement, HotkeyBinding, BacktickExpression, ShellCommand, RangeExpression, TernaryExpression, SpreadExpression, ThrowStatement, TryStatement, MatchExpression, MatchCase, PipelineExpression, LambdaExpression, InterpolatedString, RegexLiteral, CharLiteral, ThisExpression, BlockExpression, TupleExpression, AtExpression, AtAtExpression, ConfigBlock, SleepStatement, ErrorNode, StructDeclaration, ClassDeclaration, EnumDeclaration, TraitDeclaration, ProtocolDeclaration, ImplDeclaration, SetLiteral, DeferStatement, WaitExpression, WaitGroupExpression, DoWhileStatement, WhenBlock, WithStatement, DecoratorStatement, GoStatement, WaitStatement, YieldExpression, GoExpression, ChannelExpression, AsyncExpression, AwaitExpression, OnModeStatement, OffModeStatement, OnReloadStatement, OnStartStatement, OnTapStatement, OnComboStatement, OnKeyDownStatement, OnKeyUpStatement, OnMessageStatement, ModesBlock, ModeBlock, ModeDefinition, ConfigSection, InputStatement, MultipleAssignment, QueryExpression, CastExpression, HotkeyLiteral, HotkeyExpression, ArrayPattern, ObjectPattern, ConstructorPattern, OrPattern, WildcardPattern, RangePattern
In C++ but NOT in Havel ast.hv
Node Type	Notes
Module	 
ApplicationExpression	Curried function application
GetInputExpression	< source
ShellCommandExpression	$ in expr context (hv has ShellCommand instead)
ShellCommandStatement	$ as statement (hv has ShellCommand instead)
PatternLiteral	match pattern literal
GuardExpression	when guard in match
IfExpression	if-as-expression
SwitchStatement	 
SwitchCase	 
WhenModeExpression	when mode gaming
ConditionalHotkey	 
WhenBlockStatement	 
WhenStatement	reactive when
ListExpression	 
RecordExpression	 
MapExpression	#{key: val}
SetExpression	(hv has SetLiteral instead)
CollectionExpression	mixed positional+keyed
ListPattern	 
TuplePattern	 
RecordPattern	 
SpreadPattern	..rest
InterpolatedStringExpression	(hv has InterpolatedString instead)
AtomLiteral	:ok, :error
FunctionDeclaration	(hv has FnDeclaration instead)
FunctionParameter	 
TypeDeclaration	type Point = {x, y}
UnionType	type Result = Ok(a) | Error(b)
TypeAnnotation	: List(Int)
GenericTypeRef	List(Int)
StructDefinition	struct body
StructFieldDef	struct field
StructMethodDef	struct method
ClassDefinition	class body
ClassFieldDef	class field
ClassMethodDef	class method
EnumDefinition	enum body
EnumVariantDef	enum variant
TraitMethod	trait method
PartialApplication	add(5, _)
Composition	f >> g
DoExpression	do { x <- ... }
BindExpression	>>= operator
TryExpression	try-as-expression (hv has TryStatement instead)
DelStatement	del var
LazyExpression	lazy { ... }
ForceExpression	force lazy_val
ThreadExpression	thread { ... }
IntervalExpression	interval 1000 { ... }
UpdateBlockExpression	update 150 { ... }
TimeoutExpression	timeout 1000 { ... }
DevicesBlock	 
UnknownNode	 
Count: 48
In Havel ast.hv but NOT in C++
Node Type	Notes
CompoundAssignment	+=, -=, etc.
ObjectField	object field key-value pair
FnDeclaration	(C++ has FunctionDeclaration) - name mismatch
ValDeclaration	val x = ... immutable binding
ShellCommand	(C++ splits into ShellCommandExpression + ShellCommandStatement)
InterpolatedString	(C++ has InterpolatedStringExpression) - name mismatch
RegexLiteral	regex /pattern/flags
SetLiteral	(C++ has SetExpression) - name mismatch
MatchCase	match case node (C++ uses PatternLiteral/GuardExpression differently)
WhenBlock	(C++ has WhenBlockStatement) - name mismatch
ModeDefinition	mode enter/exit definition
QueryExpression	query comprehension
Count: 12 (6 unique concepts, 6 name mismatches)
Key Observations
1. Name mismatches (same concept, different names):
- C++ FunctionDeclaration ↔ Havel FnDeclaration
- C++ InterpolatedStringExpression ↔ Havel InterpolatedString
- C++ ShellCommandExpression/ShellCommandStatement ↔ Havel ShellCommand (merged)
- C++ SetExpression ↔ Havel SetLiteral
- C++ WhenBlockStatement ↔ Havel WhenBlock
- C++ TryExpression ↔ Havel TryStatement (different semantics: expr vs stmt)
2. Large gaps in C++ (48 missing): type system details (TypeAnnotation, GenericTypeRef, UnionType, Struct/Class/Enum sub-nodes), monadic ops (DoExpression, BindExpression), concurrency (ThreadExpression, IntervalExpression, TimeoutExpression, UpdateBlockExpression), lazy eval (LazyExpression, ForceExpression), functional (PartialApplication, Composition, ApplicationExpression), structural patterns (ListPattern, TuplePattern, RecordPattern, SpreadPattern), and several statement types (SwitchStatement, DelStatement, WhenModeExpression, etc.)
3. Havel-only features (6 unique): CompoundAssignment, ObjectField, ValDeclaration, RegexLiteral, ModeDefinition, QueryExpression
4. C++ has much finer granularity for type definitions (StructDefinition/StructFieldDef/StructMethodDef separate from StructDeclaration), while Havel keeps it flat. Step 1: C++ NodeType enum values (from src/havel-lang/ast/AST.h lines 43-217)
#	C++ NodeType
1	Program
2	Module
3	ImportStatement
4	UseStatement
5	WithStatement
6	HotkeyBinding
7	HotkeyExpression
8	PipelineExpression
9	BinaryExpression
10	UnaryExpression
11	UpdateExpression
12	CallExpression
13	MemberExpression
14	LambdaExpression
15	ApplicationExpression
16	ThisExpression
17	InputStatement
18	GetInputExpression
19	SleepStatement
20	WaitStatement
21	BacktickExpression
22	ShellCommandExpression
23	ShellCommandStatement
24	RepeatStatement
25	AsyncExpression
26	AwaitExpression
27	MatchExpression
28	PatternLiteral
29	GuardExpression
30	BlockStatement
31	BlockExpression
32	IfStatement
33	IfExpression
34	TernaryExpression
35	RangeExpression
36	AssignmentExpression
37	MultipleAssignment
38	CastExpression
39	ReturnStatement
40	WhileStatement
41	ForExpression
42	ForStatement
43	LoopStatement
44	DoWhileStatement
45	SwitchStatement
46	SwitchCase
47	BreakStatement
48	ContinueStatement
49	OnModeStatement
50	OffModeStatement
51	OnReloadStatement
52	OnStartStatement
53	OnMessageStatement
54	OnKeyDownStatement
55	OnKeyUpStatement
56	OnTapStatement
57	OnComboStatement
58	WhenModeExpression
59	ConditionalHotkey
60	WhenBlockStatement
61	WhenStatement
62	ListExpression
63	ArrayLiteral
64	ObjectLiteral
65	SpreadExpression
66	ConfigBlock
67	DevicesBlock
68	ModesBlock
69	ModeBlock
70	ConfigSection
71	IndexExpression
72	AtExpression
73	AtAtExpression
74	TupleExpression
75	RecordExpression
76	MapExpression
77	SetExpression
78	CollectionExpression
79	ListPattern
80	TuplePattern
81	RecordPattern
82	ObjectPattern
83	ArrayPattern
84	OrPattern
85	WildcardPattern
86	SpreadPattern
87	ConstructorPattern
88	StringLiteral
89	CharLiteral
90	RangePattern
91	InterpolatedStringExpression
92	NumberLiteral
93	BooleanLiteral
94	NullLiteral
95	AtomLiteral
96	Identifier
97	HotkeyLiteral
98	ExpressionStatement
99	LetDeclaration
100	FunctionDeclaration
101	FunctionParameter
102	DecoratorStatement
103	TypeDeclaration
104	UnionType
105	TypeAnnotation
106	GenericTypeRef
107	StructDeclaration
108	StructDefinition
109	StructFieldDef
110	StructMethodDef
111	ClassDeclaration
112	ClassDefinition
113	ClassFieldDef
114	ClassMethodDef
115	EnumDeclaration
116	EnumDefinition
117	EnumVariantDef
118	TraitDeclaration
119	TraitMethod
120	ProtocolDeclaration
121	ImplDeclaration
122	PartialApplication
123	Composition
124	DoExpression
125	BindExpression
126	TryExpression
127	ThrowStatement
128	DelStatement
129	LazyExpression
130	ForceExpression
131	ThreadExpression
132	IntervalExpression
133	UpdateBlockExpression
134	TimeoutExpression
135	YieldExpression
136	GoStatement
137	GoExpression
138	ChannelExpression
139	WaitGroupExpression
140	WaitExpression
141	DeferStatement
142	ErrorNode
143	UnknownNode
Step 2: Havel NODE_TYPES dict (from modules/lang/ast.hv lines 11-113)
#	Havel kind string
1	Program
2	BlockStatement
3	ExpressionStatement
4	NumberLiteral
5	StringLiteral
6	BooleanLiteral
7	NullLiteral
8	Identifier
9	BinaryExpression
10	UnaryExpression
11	CallExpression
12	MemberExpression
13	IndexExpression
14	AssignmentExpression
15	CompoundAssignment
16	UpdateExpression
17	ArrayLiteral
18	ObjectLiteral
19	ObjectField
20	IfStatement
21	WhileStatement
22	ForStatement
23	ForExpression
24	LoopStatement
25	RepeatStatement
26	BreakStatement
27	ContinueStatement
28	FnDeclaration
29	ReturnStatement
30	LetDeclaration
31	ValDeclaration
32	UseStatement
33	ImportStatement
34	HotkeyBinding
35	BacktickExpression
36	ShellCommand
37	RangeExpression
38	TernaryExpression
39	SpreadExpression
40	ThrowStatement
41	TryStatement
42	MatchExpression
43	MatchCase
44	PipelineExpression
45	LambdaExpression
46	InterpolatedString
47	RegexLiteral
48	CharLiteral
49	ThisExpression
50	BlockExpression
51	TupleExpression
52	AtExpression
53	AtAtExpression
54	ConfigBlock
55	SleepStatement
56	ErrorNode
57	StructDeclaration
58	ClassDeclaration
59	EnumDeclaration
60	TraitDeclaration
61	ProtocolDeclaration
62	ImplDeclaration
63	SetLiteral
64	DeferStatement
65	WaitExpression
66	WaitGroupExpression
67	DoWhileStatement
68	WhenBlock
69	WithStatement
70	DecoratorStatement
71	GoStatement
72	WaitStatement
73	YieldExpression
74	GoExpression
75	ChannelExpression
76	AsyncExpression
77	AwaitExpression
78	OnModeStatement
79	OffModeStatement
80	OnReloadStatement
81	OnStartStatement
82	OnTapStatement
83	OnComboStatement
84	OnKeyDownStatement
85	OnKeyUpStatement
86	OnMessageStatement
87	ModesBlock
88	ModeBlock
89	ModeDefinition
90	ConfigSection
91	InputStatement
92	MultipleAssignment
93	QueryExpression
94	CastExpression
95	HotkeyLiteral
96	HotkeyExpression
97	ArrayPattern
98	ObjectPattern
99	ConstructorPattern
100	OrPattern
101	WildcardPattern
102	RangePattern
Additional kind strings referenced in hv modules but NOT in NODE_TYPES dict (found in emitter/types/validator/pratt):
ConditionalHotkey, DevicesBlock, InputCommand, GetInputExpression, ShellCommandExpression/ShellCommandStatement, VarDeclaration, Assignment, BoolLiteral, TupleLiteral
Step 3: Full Comparison
A. Node types in C++ but NOT in Havel ast.hv NODE_TYPES
C++ NodeType	Notes
Module	No self-hosted equivalent
ApplicationExpression	Curried function application — no hv equivalent
PatternLiteral	No hv equivalent (hv uses specific pattern types instead)
GuardExpression	No hv equivalent (hv uses guard field on MatchCase)
WhenModeExpression	No hv equivalent
WhenBlockStatement	C++ uses this; hv uses "WhenBlock" — mismatch
WhenStatement	No hv equivalent in NODE_TYPES (not in dict)
ListExpression	No hv equivalent (hv just uses ArrayLiteral)
RecordExpression	No hv equivalent
MapExpression	No hv equivalent
CollectionExpression	No hv equivalent
ListPattern	No hv equivalent (hv uses ArrayPattern)
TuplePattern	No hv equivalent
RecordPattern	No hv equivalent (hv uses ObjectPattern)
SpreadPattern	No hv equivalent in NODE_TYPES
InterpolatedStringExpression	Name mismatch — hv uses "InterpolatedString"
AtomLiteral	Elixir-style atoms — no hv equivalent
FunctionDeclaration	Name mismatch — hv uses "FnDeclaration"
FunctionParameter	No hv equivalent (hv stores params as plain objects)
TypeDeclaration	No hv equivalent
UnionType	No hv equivalent
TypeAnnotation	No hv equivalent
GenericTypeRef	No hv equivalent
StructDefinition	No hv equivalent (hv embeds definition inline)
StructFieldDef	No hv equivalent
StructMethodDef	No hv equivalent
ClassDefinition	No hv equivalent (hv embeds definition inline)
ClassFieldDef	No hv equivalent
ClassMethodDef	No hv equivalent
EnumDefinition	No hv equivalent (hv embeds definition inline)
EnumVariantDef	No hv equivalent
TraitMethod	No hv equivalent
PartialApplication	No hv equivalent
Composition	No hv equivalent
DoExpression	No hv equivalent
BindExpression	No hv equivalent
DelStatement	No hv equivalent in NODE_TYPES
LazyExpression	No hv equivalent
ForceExpression	No hv equivalent
ThreadExpression	No hv equivalent
IntervalExpression	No hv equivalent in NODE_TYPES
UpdateBlockExpression	No hv equivalent in NODE_TYPES
TimeoutExpression	No hv equivalent in NODE_TYPES
UnknownNode	No hv equivalent
35 C++ NodeTypes missing from hv NODE_TYPES dict (excluding mismatches counted in section C).
B. Node types in Havel ast.hv NODE_TYPES but NOT in C++ NodeType enum
Havel kind	Notes
CompoundAssignment	C++ handles compound assign via AssignmentExpression.operator_ string, not separate node
ObjectField	Sub-field of ObjectLiteral — C++ uses ObjectLiteral::PairEntry struct, not separate NodeType
FnDeclaration	Name mismatch — C++ uses FunctionDeclaration
ValDeclaration	No C++ equivalent (C++ LetDeclaration has isConst flag but no distinct ValDeclaration NodeType)
BacktickExpression	No distinct C++ NodeType (C++ has BacktickExpression though — match! Actually C++ does have BacktickExpression. This belongs in C.). Wait, let me re-check. Yes, C++ has BacktickExpression. So BacktickExpression IS in C++. Striking.
ShellCommand	Name mismatch — C++ has ShellCommandExpression and ShellCommandStatement
TryStatement	Name mismatch — C++ has TryExpression
MatchCase	No C++ NodeType equivalent (C++ embeds as MatchExpression::MatchArm)
InterpolatedString	Name mismatch — C++ has InterpolatedStringExpression
RegexLiteral	No C++ NodeType (C++ StringLiteral has isRegex flag)
SetLiteral	Slight mismatch — C++ has SetExpression
WhenBlock	Name mismatch — C++ has WhenBlockStatement
ModeDefinition	No C++ NodeType (C++ ModeDefinition is a plain struct, not an ASTNode)
QueryExpression	No C++ equivalent
InputCommand	No C++ NodeType (C++ InputCommand is a plain struct, not an ASTNode)
VarDeclaration	Referenced in emitter but NOT in NODE_TYPES dict
Truly unique to Havel (not in C++ at all, not even as mismatch):
- CompoundAssignment — C++ rolls this into AssignmentExpression
- ObjectField — C++ uses PairEntry struct
- MatchCase — C++ uses MatchArm struct
- ModeDefinition — C++ has struct but no NodeType
- QueryExpression — entirely hv-specific
- ValDeclaration — no distinct C++ NodeType
C. Name mismatches (same concept, different names)
C++ NodeType	Havel kind	Concept
FunctionDeclaration	FnDeclaration	Function declaration
InterpolatedStringExpression	InterpolatedString	String with ${} interpolation
ShellCommandExpression	ShellCommand	Shell command (expression context; hv merges both into one)
ShellCommandStatement	ShellCommand	Shell command (statement context; hv merges both into one)
SetExpression	SetLiteral	Set literal {1, 2, 3}
WhenBlockStatement	WhenBlock	Conditional hotkey group
TryExpression	TryStatement	try/catch/finally
BacktickExpression	BacktickExpression	✅ Match (same name)
6 confirmed name mismatches.
FEATURES C++ ByteCompiler HANDLES THAT HAVEL EMITTER DOES NOT
FUNCTIONAL GAPS (would crash/skip at runtime)
1. Type Annotations on Declarations (emitTypeAssertionForLocal)
- C++ emits PROT_CAST assertions for let, val, and function params with type annotations
- Havel emitter ignores type annotations entirely
- Impact: type-annotated code compiles silently without runtime checks
2. Provable is Optimization (type_check_result_.provablyTrueIs)
- C++ optimizes x is SomeType → skip check, emit true if TypeChecker proved it
- C++ optimizes x is not SomeType similarly → emit false
- Havel always emits full PROT_CHECK at runtime
- Impact: performance, not correctness
3. Provable Safe Cast Skipping (type_check_result_.provablySafeCast)
- C++ skips PROT_CAST for expr as Type if TypeChecker proved the cast always succeeds
- Havel always emits PROT_CAST
- Impact: performance
4. object.freeze / object.seal / object.isFrozen / object.isSealed / object.size / object.assign Intrinsics
- C++ maps these to single opcodes (OBJECT_FREEZE, OBJECT_SEAL, etc.)
- Havel lacks these intrinsics — would call them as regular method calls (slower but works)
- Impact: performance, not crash
5. string.reverse, string.repeat, string.trimStart, string.trimEnd, string.includes, string.padStart, string.padEnd Intrinsics
- C++ maps these to single opcodes
- Havel would dispatch via CALL_METHOD at runtime
- Impact: performance
6. math.* Intrinsics (MATH_SIN, MATH_COS, etc.)
- C++ uses dedicated opcodes for ~20 math functions
- Havel dispatches via CALL_METHOD
- Impact: performance
7. bit.popcount, bit.ctz, bit.clz, bit.bswap, bit.rotl, bit.rotr Intrinsics
- C++ maps to single opcodes
- Havel dispatches via CALL_METHOD
- Impact: performance
8. format.hex, format.unhex, format.base64_encode, format.base64_decode Intrinsics
- C++ maps to single opcodes
- Havel dispatches via CALL_METHOD
- Impact: performance
9. time.now Intrinsic
- C++ → TIME_NOW opcode
- Havel → CALL_METHOD
- Impact: performance
10. struct.get / struct.set Intrinsics
- C++ → STRUCT_GET / STRUCT_SET opcodes for direct field access
- Havel emitter has no code path for struct field intrinsics
- Impact: CRASH — struct.get(x, "field") would fall through to generic method call, likely fail
11. STRUCT_NEW Opcode for Direct Struct Construction
- C++ emits STRUCT_NEW when calling a known struct type as constructor (e.g., Vec2(1, 2))
- Havel uses struct.new host function call
- Impact: performance, but struct.new host function works
12. super.method() via super Identifier
- C++ handles super.method(args) — loads parent class, OBJECT_GET_RAW, then CALL with self
- Havel handles @->method(args) via callee.isSuperCall but not super.methodName as identifier-based
- Impact: depends on parser output — if parser uses isSuperCall flag, works; if it generates Identifier("super"), would crash
13. LoopStatement with countExpr (counted loops) and condition (while-like)
- C++ compileLoopStatement handles 3 forms: infinite loop, loop N { }, loop while cond { }
- Havel only handles infinite loop { }
- Impact: CRASH — counted/conditional loop statements fall through to emitError
14. SwitchStatement as Real Control Flow
- C++ doesn't have it in compileStatement switch → falls to COMPILER_THROW
- Havel emits it as sequential case bodies without branch logic (no break/fallthrough)
- Impact: both have issues — C++ refuses, Havel produces incorrect control flow
15. DIVMOD Opcode (divmod operator \\%)
- C++ has OpCode::DIVMOD mapped from BinaryOperator::DivMod
- Havel has no code path for divmod
- Impact: CRASH if divmod operator reaches emitter
16. object.positionalIndex in ObjectLiteral
- C++ handles empty-key entries as positional elements (numeric index keys)
- Havel only handles named keys, computed keys, and spread
- Impact: positional object elements silently skipped
17. RegexLiteral vs StringLiteral.isRegex
- Havel emitter has RegexLiteral as a separate node kind
- The parser/AST doesn't use RegexLiteral — regex comes through StringLiteral with isRegex=true
- Havel handles both but RegexLiteral path is dead code
18. ValDeclaration with ListPattern (tuple destructuring)
- C++ handles ListPattern in addition to ArrayPattern for destructuring
- Havel only checks ArrayPattern and ObjectPattern
- Impact: val (a, b) = tuple skips destructuring
19. is_coroutine / Generator Detection
- C++ sets current_function->is_generator based on functionContainsYield
- Havel emitter doesn't set is_generator on compiled functions
- Impact: yield/coroutine support broken without this flag
20. TCO on Local/Upvalue Binding Calls
- C++ emits TAIL_CALL for local/upvalue/global variable calls
- Havel only emits TAIL_CALL for Identifier callee (no local/upvalue distinction)
- Impact: missed optimization for closure calls in tail position
21. with Statement Alias as Immutable
- C++ uses STORE_IMMUT_VAR for with alias
- Havel uses STORE_VAR
- Impact: with alias is mutable in Havel, immutable in C++
NAME MISMATCHES (same feature, different strings)
C++ NodeType	Havel emitter.kind
FunctionDeclaration	FnDeclaration
LetDeclaration (isConst=false)	LetDeclaration
LetDeclaration (isConst=true)	ValDeclaration
InterpolatedStringExpression	InterpolatedString
ForExpression	ForExpression
SetExpression	SetLiteral
WhenBlockStatement	WhenBlock
GoExpression (expr context)	GoExpression
GoStatement (stmt context)	GoStatement
ShellCommandExpression	ShellCommand
BacktickExpression	BacktickExpression
DecoratorStatement	DecoratorStatement