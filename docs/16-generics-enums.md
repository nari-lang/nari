# Generics and Enums

Advanced type system features for expressing generic algorithms and sum types.

## Generic Type Parameters

Type declarations can include generic parameters for reusable data structures.

### Type Declaration Syntax

```nari
type Box<T> {
    value: T;
}

type Pair<A, B> {
    first: A;
    second: B;
}

type Result<T, E> {
    // Used with enum variants
}
```

Generic parameters are identifiers (conventionally single uppercase letters) that represent type variables.

**Note:** Generic parameters are erased at runtime: values are not checked against `T` at runtime boundaries, but annotations that mention them are still checked statically where the checker can prove a mismatch.

## Enum Types

Enums (enumerations) define sum types with multiple variants.

### Basic Enum Syntax

```nari
enum Direction {
    North,
    South,
    East,
    West
}

enum Status {
    Pending,
    InProgress,
    Completed,
    Failed
}
```

### Enums with Generic Parameters

```nari
enum Option<T> {
    Some(T),
    None
}

enum Result<T, E> {
    Ok(T),
    Err(E)
}
```

### Variant Types

Enums support three kinds of variants:

#### 1. Unit Variants

Simple variants with no associated data:

```nari
enum Bool {
    True,
    False
}
```

#### 2. Tuple Variants

Variants that hold unnamed data:

```nari
enum Option<T> {
    Some(T),      // Holds one value
    None          // Holds nothing
}

enum Result<T, E> {
    Ok(T),        // Holds success value
    Err(E)        // Holds error value
}
```

#### 3. Struct Variants

Variants with named fields:

```nari
enum Message {
    Text { content: string },
    Image { url: string, width: number, height: number }
}

let msg = Message::Image("photo.png", 640, 480);

match msg {
    Message::Text(data)  => print("text: " + data.content),
    Message::Image(data) => print("image: " + data.url + " " + to_string(data.width))
}
```

The constructor takes positional arguments in field order and the bound value
in a match arm is an object with the named fields.

## Creating Enum Values

Refer to enum variants through their enum name using `::`:

```nari
enum Direction {
    North,
    South
}

let d = Direction::North;          // unit variant: a value, no parentheses
let success = Result::Ok(42);      // tuple variant: constructor call
let failure = Result::Err(Error::ParseError("something went wrong"));
```

Scoping makes variant ownership explicit and prevents collisions between
enums. For example, two enums may both declare a `Pending` variant and they
remain distinct as `First::Pending` and `Second::Pending`. An unscoped
reference to a variant name shared by multiple enums is a compile-time error.

Unit variants are values (`OS::Linux`, `Option::None`), while variants with
data are called like functions (`Result::Ok(value)`,
`Error::ParseError(message)`). The short prelude names `Ok`, `Err`, `Some`,
and `None` are still accepted for compatibility, but scoped names are
preferred.

In the interactive REPL, typing an enum name by itself (for example `OS` or
`Result`) prints its variants and their payload types.

An enum value knows which variant it is without storing that in a visible
field. `keys()` and printing only show real data and methods, for example,
`print(Result::Ok(42))` prints `Ok(42)`. There is no supported way to fake an
enum value with a hand-made object: `match` and the `?` operator only recognize
values built by a variant constructor.

The standard library provides `Result` and `Option`, whose values also come
with helper methods:

- **Option:** `is_some()`, `is_none()`, `unwrap()`, `unwrap_or(default)`,
  `map(fn)`, `and_then(fn)`, `or_else(fn)`, `filter(fn)`
- **Result:** `is_ok()`, `is_err()`, `unwrap()`, `unwrap_or(default)`,
  `unwrap_err()`, `map(fn)`, `map_err(fn)`, `and_then(fn)`, `or_else(fn)`

```nari
let x = Option::Some(42);
print(x.unwrap());          // 42
print(x.map(func(v) { return v * 2; }).unwrap());  // 84

let r = Result::Ok(10);
print(r.is_ok());           // true
print(r.unwrap_or(0));      // 10
```

## Pattern Matching

Match expressions destructure enum values and bind variables.

### Basic Match Syntax

```nari
match expression {
    pattern1 => result1,
    pattern2 => result2,
    pattern3 => result3
}
```

### Pattern Types

#### Variant Patterns

Match and destructure enum variants:

```nari
let result = Result::Ok(42);

match result {
    Result::Ok(value) => print("Success: " + to_string(value)),
    Result::Err(error) => print("Error: " + error)
}
// Prints: "Success: 42"
```

The pattern `Result::Ok(value)` matches `Ok` variants and binds the data to
`value`. Qualified patterns also check the owning enum, so `A::X` never
matches a value of `B::X`.

Unqualified patterns such as `Ok(value)`, `Err(error)`, or `None` still work
when the variant name is unique across the enums in scope; qualification is
only required to disambiguate colliding variant names.

#### Literal Patterns

Match specific values:

```nari
func classify(n: int) -> string {
    return match n {
        0 => "zero",
        1 => "one",
        2 => "two",
        _ => "other"
    };
}

print(classify(1));  // "one"
print(classify(99)); // "other"
```

#### Binding Patterns

Bind any value to a variable:

```nari
let x = 42;

match x {
    value => print("The value is: " + to_string(value))
}
// Prints: "The value is: 42"
```

#### Wildcard Pattern

Match anything without binding:

```nari
match someValue {
    Result::Ok(_) => print("Success (don't care about value)"),
    Result::Err(_) => print("Error (don't care about details)")
}
```

### Match Expression Evaluation

- Match tries each arm in order
- First matching pattern wins
- Match expression returns the arm's result value
- All arms must be exhaustive (or use wildcard as last resort)

```nari
let result = match value {
    pattern1 => expr1,  // If pattern1 matches, return expr1
    pattern2 => expr2,  // Else if pattern2 matches, return expr2
    _ => exprDefault    // Else return exprDefault
};
```

## Common Patterns

### Option<T> Pattern

Represent optional values:

```nari
func find(arr: any[], predicate: (item: any) => bool) -> Option<any> {
    for (item in arr) {
        if (predicate(item)) {
            let some = Some(item);
            return some;
        }
    }
    return None();
}

let numbers = [1, 2, 3, 4, 5];
let found = find(numbers, func(x) { return x > 3; });

match found {
    Some(value) => print("Found: " + to_string(value)),
    None => print("Not found")
}
// Prints: "Found: 4"
```

### Result<T, E> Pattern

Represent operations that can fail:

```nari
func safeDivide(a: number, b: number) -> Result<number, string> {
    if (b == 0) {
        let err = Err("Division by zero");
        return err;
    }
    let ok = Ok(a / b);
    return ok;
}

let result = safeDivide(10, 2);

match result {
    Ok(value) => print("Result: " + to_string(value)),
    Err(error) => print("Error: " + error)
}
// Prints: "Result: 5"
```

### Chaining Operations

Transform Result values while preserving errors:

```nari
func mapResult(result: Result<any, any>, transform: (value: any) => any) -> Result<any, any> {
    return match result {
        Ok(value) => Ok(transform(value)),
        Err(error) => Err(error)
    };
}

func unwrapOr(result: Result<any, any>, defaultValue: any) -> any {
    return match result {
        Ok(value) => value,
        Err(_) => defaultValue
    };
}

let result = Ok(5);
let doubled = mapResult(result, func(x) { return x * 2; });
print(unwrapOr(doubled, 0));  // 10

let failed = Err("error");
let attempted = mapResult(failed, func(x) { return x * 2; });
print(unwrapOr(attempted, -1));  // -1
```

## Practical Examples

### Input Validation

```nari
func parseNumber(str: string) -> Result<number, string> {
    // Validation logic here
    let num = to_number(str);
    if (isValid) {
        let ok = Ok(num);
        return ok;
    }
    let err = Err("Invalid format");
    return err;
}

func processInput(input: string) -> Result<any, string> {
    let parseResult = parseNumber(input);
    
    return match parseResult {
        Ok(num) => validateRange(num),
        Err(error) => Err(error)
    };
}

let result = processInput("42");
match result {
    Ok(n) => print("Valid: " + to_string(n)),
    Err(e) => print("Invalid: " + e)
}
```

### Safe Array Access

```nari
func at(arr: any[], index: int) -> Option<any> {
    if (index >= 0 && index < arr.length()) {
        let some = Some(arr[index]);
        return some;
    }
    return None();
}

let numbers = [10, 20, 30];
let item = at(numbers, 1);

match item {
    Some(value) => print("Item: " + to_string(value)),
    None => print("Index out of bounds")
}
// Prints: "Item: 20"
```

### Error Propagation

```nari
func readConfig(filename: string) -> Result<any, string> {
    let fileResult = read_file(filename);
    
    return match fileResult {
        Ok(content) => parseConfig(content),
        Err(error) => Err("Failed to read: " + error)
    };
}

func parseConfig(content: string) -> Result<any, string> {
    // Parsing logic
    if (valid) {
        let ok = Ok(config);
        return ok;
    }
    let err = Err("Invalid format");
    return err;
}
```

## Limitations

### Current Limitations

1. **Generic constraints:** No way to constrain generic parameters
2. **Nested patterns:** Complex nested pattern matching is limited
3. **Type inference:** Generic type arguments are inferred at named call sites when structural unification can bind them, unconstrained parameters fall back to `any`.
4. **Exhaustiveness checking:** No compile-time checks for missing match arms

## Best Practices

### 1. Use Result for Errors

Prefer Result<T, E> over exceptions for expected errors:

```nari
// Good
func safeDivide(a: number, b: number) -> Result<number, string> {
    if (b == 0) {
        let err = Err("Division by zero");
        return err;
    }
    let ok = Ok(a / b);
    return ok;
}

// Avoid
func unsafeDivide(a: number, b: number) -> number {
    if (b == 0) {
        panic("Division by zero");
    }
    return a / b;
}
```

### 2. Use Option for Nullable Values

Prefer Option<T> over null:

```nari
// Good
func findUser(id: number) -> Option<any> {
    if (exists) {
        let some = Some(user);
        return some;
    }
    return None();
}

// Avoid
func findUser(id: number) -> any {
    if (exists) {
        return user;
    }
    return null;
}
```

### 3. Handle All Cases

Always handle all variants:

```nari
// Good - handles all cases
match result {
    Ok(value) => processValue(value),
    Err(error) => handleError(error)
}

// Risky - might miss cases
match result {
    Ok(value) => processValue(value),
    _ => "ignored"
}
```

### 4. Don't Redefine Variant Constructors

Constructors are generated from the `enum` declaration, so there is nothing
to write. If you define your own function with a variant's name (say, your
own `Ok`), it shadows the generated constructor, downstream code that
expects real enum values (libraries returning `Result`, `match`, `?`) will
no longer recognize what it produces.

## Next Steps

- [Error Handling](10-error-handling.md) - Error handling strategies
- [Custom Types](07-custom-types.md) - Product types with struct-like data
- [C Foreign Function Interface](17-ffi.md) - Call C library functions directly from Nari
