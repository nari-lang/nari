# Data Types

Nari is statically typed: named functions, methods, and class fields must declare their types, variables infer their types from initializers, and the compiler checks the whole program before any code runs. Values crossing dyn boundaries, anything typed as `any`/`unknown`, native modules, FFI, `eval`, or precompiled `.naric` modules, are re-checked at runtime against the annotated type they flow into.

## Primitive Types

### Number

Numbers in Nari can be integers or floating-point:

```nari
let integer = 42;
let negative = -17;
let float = 3.14159;
let zero = 0;
let hexLower = 0xff;
let hexUpper = 0xDEADBEEF;
```

Numbers use signed 48-bit integers or double-precision floats internally. Integer
results outside `-140737488355328` through `140737488355327` promote to floats.
Large floats may round values that cannot be represented exactly.

### String

Strings represent text:

```nari
let str1 = "Hello";
let str2 = "World";
let answer = 42;
let template = `Value: {answer}`;
let empty = "";
```

Only double quotes and backticks delimit a string. Single quotes are not string
delimiters.

An interpolation slot must not begin with a numeric literal. `` `{answer}` ``
and `` `{answer + 1}` `` both work, but `` `{42}` `` and `` `{1 + 1}` `` are
parse errors. Bind the number to a name first.

Strings are immutable. See [String Methods](13-string-methods.md) for operations.

### Boolean

Boolean values represent true/false:

```nari
let isTrue = true;
let isFalse = false;
```

### Null

Represents the absence of a value:

```nari
let empty = null;
let uninitialized: any;  // Also null (annotation required with no initializer)
let maybe_count: int? = null;
```

## Composite Types

### Arrays

Ordered collections of values:

```nari
let numbers = [1, 2, 3, 4, 5];
let mixed = [42, "text", true, null];
let nested = [[1, 2], [3, 4]];
let empty = [];
```

**Array Access:**
```nari
let arr = [10, 20, 30];
print(arr[0]);      // 10
print(arr[1]);      // 20
arr[2] = 40;        // Modify element
```

**Array Type Annotation:**

A `let` infers the array type from its initializer (`[1, 2, 3]` infers
`int[]`), or you can pin it: `let xs: number[] = [];`. `number[]` and
`string[]` are also used in parameters, `->` return types, and `type`/`class`
fields, alongside the equivalent `Array<number>` spelling.

```nari
type Config {
    ports: number[];
    hosts: string[]
}

func total(values: number[]) -> number {
    let sum = 0;
    for (v in values) {
        sum = sum + v;
    }
    return sum;
}

print(total([1, 2, 3]));   // 6
```

See [Array Methods](14-array-methods.md) for operations.

### Byte Arrays

A packed, mutable array of bytes (integers `0`–`255`), created with the
`bytes()` constructor. There is no literal syntax.

```nari
let empty = bytes();            // empty
let zeros = bytes(3);           // [0, 0, 0] as bytes
let hi = bytes([104, 105]);     // from an array of ints
let text = bytes("hi");         // a string's raw bytes; same value as above
let copy = bytes(hi);           // an independent copy
```

Indexing reads and writes single bytes as ints. Writes are checked: a value
outside `0`–`255`, or an index outside the current length, is an error. 
Use `push` to grow, out-of-range reads give `null`.

```nari
let b = bytes([1, 2, 3]);
print(b[0]);        // 1
b[0] = 255;
b.push(4);
print(b.length);    // 4 (b.length or b.length())
print(b);           // bytes([255, 2, 3, 4])
```

Bytes support `length`, `push`, `pop`, `slice`, `concat`, `reverse`, `fill`,
`includes`, `index_of`, `to_array`, and `to_string`, plus `bytes + bytes`
concatenation. Equality and ordering compare contents byte by byte, iteration
and spread yield ints, and an empty bytes value is falsy like an empty array.
`to_string()` decodes the bytes back into a string, and JSON renders bytes as
an array of numbers. `fs.write_file`/`fs.append_file` accept bytes and write
them raw. `fs.read_file_bytes` reads a file back as bytes.

### Objects

Key-value maps (also called dictionaries or hash maps):

```nari
let person = {
    name: "Alice",
    age: 30,
    city: "Boston"
};

let empty = {};
```

**Object Access:**
```nari
let person = { name: "Alice", age: 30, city: "Boston" };

// Dot notation
print(person.name);     // "Alice"
person.age = 31;        // Modify

// Bracket notation
print(person["city"]);  // "Boston"
let key = "name";
print(person[key]);     // "Alice"
```

**Nested Objects:**
```nari
let config = {
    server: {
        host: "localhost",
        port: 8080
    },
    database: {
        name: "mydb"
    }
};

print(config.server.port);  // 8080
```

See [Object Methods](15-object-methods.md) for operations.

### Functions

Functions are first-class values:

```nari
let add = func(a, b) {
    return a + b;
};

let greet = func(name) {
    return "Hello, " + name;
};

print(typeof(add));  // "function"
```

See [Functions](06-functions.md) for details.

## Custom Types

Define structured types with type declarations:

```nari
type Person {
    name: string;
    age: number;
    email: string
}

let user = {
    name: "Alice",
    age: 25,
    email: "alice@example.com"
};
```

See [Custom Types](07-custom-types.md) for details.

## Type Expressions

Type annotations are full expressions, not just names:

```nari
func pick(flag: bool, x: int | string) -> int | string | null {
    return x;
}

func maybe_len(s?: string) -> int {        // optional parameter
    if (s != null) { return s.length(); }  // narrowing makes s a string here
    return 0;
}

type Alias = { x: int, y?: string } | null;  // alias of a structural type

func first(p: [int, string]) -> int {
    return p[0];
}

func apply(f: (a: int) => int, v: int) -> int {
    return f(v);
}

func total(groups: Array<Array<int>>) -> int {
    let sum = 0;
    for (g in groups) {
        for (n in g) { sum = sum + n; }
    }
    return sum;
}
```

The forms are:

| Form | Meaning | Example |
| --- | --- | --- |
| Named | primitives (`int`, `float`, `number`, `string`, `bool`, `boolean`, `null`, `bytes`, `regex`), classes, enums, `type` declarations, generic type parameters | `string`, `Point`, `T` |
| Union / optional | `A \| B`, and `T?` as sugar for `T \| null` | `int \| string`, `string?` |
| Array | postfix `[]`, fixed-size `[N]` (FFI fields), `Array<T>` | `int[]`, `u8[16]`, `Array<int>` |
| Tuple | fixed-length, positional element types | `[int, string]` |
| Object | structural shape; `?` marks an optional field | `{ x: int, y?: string }` |
| Function | parameter types (named, `b?: T`, `...rest: T[]`) and result | `(a: int, b?: string) => bool` |
| Generic | `Name<Arg, ...>`: `Array<T>`, `Map<K, V>`, `Result<T, E>`, `Handle<T>`, user classes/types | `Map<string, int>`, `Handle<Result<string[], string>>` |
| Special | `void` (no value), `any` (unchecked), `unknown` (must narrow first), `never` (unreachable) | `-> void`, `x: unknown` |

Parenthesized types group as usual: `(int | string)[]` is an array of unions.
Type aliases use `type Name = TypeExpr` (the older `type Name TypeExpr` form
also works), and generic aliases substitute their parameters:
`type Pair<T> = [T, T];`.

## Type Checking

### Static and Runtime Checking

The compiler checks the whole program before running it:

- **Required annotations.** Every parameter and the return type of named
  functions and methods, and every class field, must be annotated. Constructors
  need no return type. Lambdas may omit annotations, their parameter types are
  inferred from context and default to `any`.
- **Variables.** `let`/`const` types are inferred from the initializer.
  Annotating a variable pins its type, an uninitialized variable must be
  annotated. Inferred variables widen by union when reassigned.
- **Compatibility.** Assignments, arguments, returns, field defaults, and
  operator operands are checked. `int` widens to `float`/`number`, a subclass
  value fits a parent-typed slot, structural object types match by field.
  Function-typed values follow the language's call semantics: extra arguments
  are ignored and omitted ones arrive as `null`, policed at runtime for typed
  parameters.
- **Returns.** A non-`void` function must return on every path: falling off
  the end (which produces `null`) is a compile-time error unless the return
  type includes `null`. Declaration-only bodies (`func f() -> int {}`) are
  exempt. `?` propagation returns are checked exactly like explicit `return`s.
- **Unknown names.** Annotating with a type that is not a primitive, a
  declared class/enum/type, or a generic parameter is an error.
- **Narrowing.** After `x != null`, `x`'s type drops `null`. After
  `typeof(x) == "int"`, `x` narrows to `int` in that branch. This is how
  `unknown` values are used safely.

Values that cross a dyn boundary, an argument arriving from an `any`
variable, a native module, FFI, `eval`/`--repl` input, or a `.naric` module are re-checked when they enter a typed parameter, 
return, or annotated variable. A mismatch is a runtime `TypeError` naming the expected type, the
actual type, and the function involved. Union, tuple, object, array-element,
and class-hierarchy rules apply at runtime just as they do statically. Generic
arguments are erased except for container shapes (`Array<T>`, `Map<K, V>`),
whose elements/values are checked.

### typeof Operator

Get the type of a value as a string:

```nari
print(typeof(42));          // "int"
print(typeof(3.14));        // "float"
print(typeof("text"));      // "string"
print(typeof(true));        // "bool"
print(typeof([1, 2]));      // "array"
print(typeof(bytes()));     // "bytes"
print(typeof({a: 1}));      // "object"
print(typeof(func(){}));    // "function"
print(typeof(null));        // "null"
```

### Type Checking Functions

Built-in functions for type checking:

```nari
let value = 42;

is_number(value);    // true
is_string(value);    // false
is_bool(value);      // false
is_array(value);     // false
is_bytes(value);     // false
is_object(value);    // false
is_function(value);  // false

// Examples
is_number(42);               // true
is_string("hello");          // true
is_bool(false);              // true
is_array([1, 2, 3]);         // true
is_object({a: 1});           // true
is_function(func(){});       // true
```

## Type Conversion

### To Number

```nari
let n1 = to_number("42");        // 42
let n2 = to_number("3.14");      // 3.14
let n3 = to_number(true);        // 1
let n4 = to_number(false);       // 0
let n5 = to_number("abc");       // 0 (invalid)
```

### To String

```nari
let s1 = to_string(42);          // "42"
let s2 = to_string(3.14);        // "3.14"
let s3 = to_string(true);        // "true"
let s4 = to_string([1, 2]);      // "[1, 2]"
let s5 = to_string({a: 1});      // "{a: 1}"
```

### To Boolean

```nari
let b1 = to_bool(42);            // true (non-zero)
let b2 = to_bool(0);             // false
let b3 = to_bool("text");        // true (non-empty)
let b4 = to_bool("");            // false (empty)
let b5 = to_bool(null);          // false
let b6 = to_bool([]);            // false (empty array)
let b7 = to_bool([1]);           // true (non-empty)
```

## Truthiness and Falsiness

Values that evaluate to `false` in boolean context:
- `false`
- `null`
- `0`
- `""` (empty string)
- `[]` (empty array)
- `bytes()` (empty byte array)
- `{}` (empty object)

All other values are truthy:

```nari
if (42) {           // truthy
    print("yes");
}

if ("") {           // falsy
    print("no");
}

if ([1, 2]) {       // truthy (non-empty)
    print("yes");
}
```

## Type Coercion

### Automatic Coercion

Some operators automatically coerce types:

```nari
// `+` concatenates when either operand is a string. It never reads a
// string as a number, so this gives "53" and not 8.
print("5" + 3);         // "53"
print(5 + "3");         // "53"
```

```nari
// Arithmetic coerces to number
print(true + 1);        // 2 (true -> 1)

// String concatenation with +
print(42 + " items");   // "42 items"
```

### Comparison

Comparison does not coerce. Two values of different type classes are never equal,
and they have no order:

```nari
print(5 == "5");        // false - a number is never equal to a string
print(0 == false);      // false - a number is never equal to a bool
print(null == null);    // true  - same class, same value
print(5 < "50");        // false - no order across type classes
```

Convert first to compare across classes:

```nari
print(5 == to_number("5"));   // true
print(to_string(5) == "5");   // true
```

Refer to [Operators](04-operators.md) for the full rule and for `===`.

## Handles (Advanced)

`spawn` blocks evaluate to `Handle<T>`, where `T` is the inferred type of the
values returned by the spawn body. `.await` waits for completion and produces a
value of type `T`:

```nari
func makeCounterHandle() -> Handle<int> {
    return spawn {
        return 42;
    };
}

let handle: Handle<int> = makeCounterHandle();
let value: int = handle.await;
print(value);  // 42

let resultHandle: Handle<Result<string[], string>> = spawn {
    return Ok(["a", "b"]);
};
let result: Result<string[], string> = resultHandle.await;

print(typeof(handle));  // "handle"
```

If the spawn body can fall through without returning, its result type includes
`null` (for example, `Handle<int | null>`). `Handle` requires exactly one type
argument. A bare lowercase `handle` annotation is still accepted as an untyped
handle (`Handle<any>`); library functions and native modules return typed handles,
such as `Handle<Result<string[], string>>` for `fs.list_dir`.

See [Asynchronous Programming](08-async.md) for details.

## Next Steps

- [Operators](04-operators.md) - Learn about operators
- [Custom Types](07-custom-types.md) - Define structured types
- [Array Methods](14-array-methods.md) - Array operations
- [Object Methods](15-object-methods.md) - Object operations
