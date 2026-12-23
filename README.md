# tiny-lua

tiny-lua is a small Lua interpreter in a single C++20 source file, written from scratch. It uses only the C++ standard library and has no third-party dependencies.

It runs scripts in the Lua language with the `string`, `table`, `math` and `os` libraries. Scripts can be paused and resumed from the host, and the host can add its own functions and module loader.

## Using it

```cpp
#include "tiny-lua.hpp"

tinylua::Runtime runtime;
std::string error;
runtime.setPrint([](std::string_view text) { /* show text */ });
runtime.execute("print(1 + 2)", "example", error);
```

- `Runtime` runs chunks, reads and writes globals and tables, and wraps host functions (`function`) as Lua values.
- `Routine` runs a Lua function that may pause (`Runtime::pause`) and is resumed later by the host.
- `setLoader` lets `require` find modules; `embedded.hpp` and `src/cmake/embed.cmake` build Lua files into a program as such modules.

## Directory layout

```
CMakeLists.txt        build definition (standalone or add_subdirectory)
src/
  tiny-lua.hpp        the interface
  tiny-lua.cpp        the interpreter
  embedded.hpp        modules built into a program
  cmake/embed.cmake   lua_embed(): turns Lua files into such modules
tests/                test executable
```

## Building

```
cmake -S . -B build
cmake --build build
ctest --test-dir build
```

As part of a larger project, `add_subdirectory(tiny-lua)` gives the static library `tiny_lua` and the `lua_embed()` function.
