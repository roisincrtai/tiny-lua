#include "tiny-lua.hpp"
#include "smod.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <thread>

namespace {
using swiftpal::lua::Runtime;
using swiftpal::lua::Value;
int failures = 0;

void check(bool condition, const char *description) {
    if (!condition) {
        std::fprintf(stderr, "%s\n", description);
        ++failures;
    }
}

bool run(Runtime &runtime, std::string_view source) {
    std::string error;
    if (!runtime.execute(source, error)) {
        std::fprintf(stderr, "Lua: %s\n", error.c_str());
        return false;
    }
    return true;
}

void synthetic() {
    Runtime runtime;
    check(run(runtime, "a=-2^2 b=2^-3 c=2^3^2 d=0x1e-2 e=-7%3 f=4+3*2"), "Execute Lua numeric operators");
    check(runtime.global("a") == Value(-4.0) && runtime.global("b") == Value(0.125) &&
          runtime.global("c") == Value(512.0) && runtime.global("d") == Value(28.0) &&
          runtime.global("e") == Value(2.0) && runtime.global("f") == Value(10.0), "Lua precedence and modulo match language rules");
    check(run(runtime, "truth=(0 and '') or false fallback=false and missing.field zero=0 or 9"), "Short-circuit expressions execute safely");
    check(runtime.global("truth") == Value(std::string{}) && runtime.global("fallback") == Value(false) &&
          runtime.global("zero") == Value(0.0), "Only false and nil are false values");
    check(run(runtime, "t={1,2,[0]='zero',name=true} alias=t alias.name=nil same=t==alias n=#t s=#'abc'"), "Table construction and assignment execute");
    const auto table = runtime.global("t");
    check(runtime.field(table, 0.0) == Value(std::string("zero")) &&
          std::holds_alternative<std::monostate>(runtime.field(table, std::string("name"))) &&
          runtime.global("same") == Value(true) && runtime.global("n") == Value(2.0) &&
          runtime.global("s") == Value(3.0), "Table identity, nil removal, zero key and lengths work");
    check(runtime.entries(table).size() == 3, "Table iteration returns populated fields");
    check(run(runtime, "first=1 second=2 first,second=second,first local first=9 seen=first"), "Parallel assignment and locals execute");
    check(runtime.global("first") == Value(2.0) && runtime.global("second") == Value(1.0) &&
          runtime.global("seen") == Value(9.0), "Assignment evaluates right-hand values before writes");
    check(run(runtime, "seen=first"), "New chunk resolves globals");
    check(runtime.global("seen") == Value(2.0), "Locals do not leak across chunks");
    check(run(runtime, "--[=[ignored]=]\ntext=[==[\nhello\r\nworld]==] esc='a\\x00b\\065'"), "Long strings, comments and escapes execute");
    check(runtime.global("text") == Value(std::string("hello\nworld")) &&
          runtime.global("esc") == Value(std::string("a\0bA", 4)), "String normalization and binary escapes work");
    check(run(runtime, "operatorText='not' small=0.0000001..'!'"), "Operator names can be string literals");
    check(runtime.global("operatorText") == Value(std::string("not")) &&
          runtime.global("small") == Value(std::string("1e-07!")), "Small numbers preserve their value during concatenation");
    std::string error;
    check(!runtime.execute("before=1 broken={", error) && !error.empty() &&
          std::holds_alternative<std::monostate>(runtime.global("before")), "Syntax errors do not partially execute a chunk");
    check(!runtime.execute("x=nil.field", error), "Reject indexing nil");
    check(!runtime.execute("goto missing", error) && !error.empty(), "Invalid control flow produces an explicit error");
}

void language() {
    Runtime runtime;
    check(run(runtime, R"(
        local function fib(n) if n < 2 then return n end return fib(n-1) + fib(n-2) end
        f10 = fib(10)
        local counters = {}
        for i = 1, 3 do counters[i] = function() return i end end
        closures = counters[1]() + counters[2]() * 10 + counters[3]() * 100
        local function pack(...) return select('#', ...), ... end
        n, a, b = pack(7, nil, 9)
        local t = {}
        for k, v in pairs({x=1, y=2, 5}) do t[#t+1] = tostring(k) end
        table.sort(t)
        keys = table.concat(t, ',')
        local s = 0
        for i, v in ipairs({4, 5, 6}) do s = s + i * v end
        ipairsSum = s
        local w = 0 repeat w = w + 1 until w >= 4
        whileCount = 0 while whileCount < 6 do whileCount = whileCount + 1 if whileCount == 5 then break end end
        repeatCount = w
        for i = 1, 3 do
            if i == 2 then goto continue end
            gotoSum = (gotoSum or 0) + i
            ::continue::
        end
        ok, message = pcall(function() error('boom') end)
        ok2, value = pcall(function() error({code=3}) end)
        code = value.code
        formatted = string.format('%05.1f|%-3d|%x|%s|%q', 3.14159, 7, 255, nil, 'a"b')
        found1, found2 = string.find('hello world', 'o w')
        matched = string.match('key = value', '(%w+)%s*=%s*(%w+)')
        replaced, count = string.gsub('a.b.c', '%.', '/')
        words = {} for word in string.gmatch('one two three', '%a+') do words[#words+1] = word end
        upper = ('abc'):upper()
        local mt = {__index = function(t, k) return k .. '!' end, __add = function(a, b) return 42 end}
        local obj = setmetatable({}, mt)
        indexed = obj.hello
        added = obj + 1
        bits = bit32.bor(bit32.lshift(1, 4), 3)
        floored = math.floor(-2.5)
        packed = table.pack(1, 2, 3).n
        varargs = select(2, 'a', 'b', 'c')
    )"), "Execute Lua functions, loops, closures, metatables and libraries");
    check(runtime.global("f10") == Value(55.0), "Recursive local functions");
    check(runtime.global("closures") == Value(321.0), "Loop variables are fresh per iteration for closures");
    check(runtime.global("n") == Value(3.0) && runtime.global("a") == Value(7.0) &&
          std::holds_alternative<std::monostate>(runtime.global("b")), "Varargs, select and multiple results");
    check(runtime.global("keys") == Value(std::string("1,x,y")), "pairs visits every key");
    check(runtime.global("ipairsSum") == Value(32.0), "ipairs iterates the sequence");
    check(runtime.global("repeatCount") == Value(4.0) && runtime.global("whileCount") == Value(5.0), "repeat and while with break");
    check(runtime.global("gotoSum") == Value(4.0), "goto continue idiom");
    check(runtime.global("ok") == Value(false) && runtime.global("code") == Value(3.0), "pcall catches errors and error objects");
    check(runtime.global("formatted") == Value(std::string("003.1|7  |ff|nil|\"a\\\"b\"")), "string.format conversions");
    check(runtime.global("found1") == Value(5.0) && runtime.global("found2") == Value(7.0), "string.find");
    check(runtime.global("matched") == Value(std::string("key")), "string.match captures");
    check(runtime.global("replaced") == Value(std::string("a/b/c")) && runtime.global("count") == Value(2.0), "string.gsub");
    check(runtime.field(runtime.global("words"), 3.0) == Value(std::string("three")), "string.gmatch");
    check(runtime.global("upper") == Value(std::string("ABC")), "String methods through the string metatable");
    check(runtime.global("indexed") == Value(std::string("hello!")) && runtime.global("added") == Value(42.0), "Metamethods");
    check(runtime.global("bits") == Value(19.0), "bit32 library");
    check(runtime.global("floored") == Value(-3.0) && runtime.global("packed") == Value(3.0) &&
          runtime.global("varargs") == Value(std::string("b")), "math, table.pack and select");
    std::vector<swiftpal::lua::Value> results;
    std::string error;
    auto native = runtime.function([](Runtime &, std::span<const Value> args) -> std::vector<Value> {
        return {Value(std::get<double>(args[0]) * 2)};
    });
    runtime.setGlobal("double", native);
    check(run(runtime, "doubled = double(21)") && runtime.global("doubled") == Value(42.0), "Host functions are callable from Lua");
    check(runtime.call(runtime.global("double"), std::vector<Value>{Value(4.0)}, results, error) && results.size() == 1 &&
          results[0] == Value(8.0), "Host can call Lua-visible functions");
}

void modules() {
    Runtime runtime;
    check(std::holds_alternative<std::monostate>(runtime.global("require")), "No modules without a loader");
    int loads = 0;
    runtime.setLoader([&](std::string_view name) -> std::optional<std::string> {
        ++loads;
        if (name == "numbers") return "local m = {}\nfunction m.twice(x)\nreturn 2 * x\nend\nreturn m";
        if (name == "broken") return "\nlocal = 3";
        return std::nullopt;
    });
    check(run(runtime, "a = require 'numbers' b = require 'numbers' c = a.twice(4)"), "Load a module");
    check(loads == 1 && runtime.global("a") == runtime.global("b") && runtime.global("c") == Value(8.0), "A module is loaded once");
    std::string error;
    check(!runtime.execute("require 'missing'", "main.lua", error) && error == "main.lua:1: module 'missing' not found", "Report a missing module");
    check(!runtime.execute("require 'broken'", "main.lua", error) && error.starts_with("broken.lua:2:"), "Report the place of an error in a module");
    check(!runtime.execute("local m = require 'numbers'\n\nm.twice({})", "main.lua", error) && error.starts_with("numbers.lua:3:"), "Error inside a module");
    const auto &trace = runtime.trace();
    check(trace.size() == 2 && trace[0].chunk == "numbers.lua" && trace[0].line == 3 && trace[1].chunk == "main.lua" && trace[1].line == 3,
          "The trace names every place on the way to an error");
    check(!runtime.execute("local function f() error('no', 2) end\nf()", "main.lua", error) && error == "main.lua:2: no", "Error levels");
}

void garbage() {
    Runtime runtime;
    runtime.collectGarbage();
    check(run(runtime, R"(
        kept, list = { name = 'kept' }, {}
        local function counter()
            local n = { 0 }
            return function() n[1] = n[1] + 1 return n[1] end
        end
        local count = counter()
        local function waste(n)
            local last
            for i = 1, n do last = { i, { i } } end
            return last
        end
        local function pair(a, b) return a[1] + b[2][1] end
        sum = 0
        for _, item in ipairs({ { 1 }, { 2 }, { 3 } }) do
            sum = sum + pair({ item[1] }, waste(20000)) + count()
        end
        local t = setmetatable({}, { __index = function(_, key) waste(15000) return { key } end })
        joined = t.x[1] .. t.y[1]
        list[#list + 1], list[#list + 2] = waste(20000), { waste(20000) }
        table.sort(list, function(a, b) waste(15000) return #a < #b end)
        size = #list
    )"), "Run a program that makes many tables");
    check(runtime.objects() < 45000, "Unreachable tables are used again");
    check(runtime.global("sum") == Value(60012.0) && runtime.global("joined") == Value(std::string("xy")) && runtime.global("size") == Value(2.0),
          "Values in use survive");
    check(runtime.field(runtime.global("kept"), std::string("name")) == Value(std::string("kept")), "Globals survive");
}

void garbageWithoutAsking() {
    Runtime runtime;
    runtime.setLoader([](std::string_view name) -> std::optional<std::string> {
        if (name == "kept") return "return { word = 'kept' }";
        return std::nullopt;
    });
    check(run(runtime, "first = require 'kept'"), "A module is loaded before any garbage");
    const Value held = runtime.newTable();
    runtime.setField(held, std::string("word"), std::string("held"));
    runtime.keep(held);
    check(run(runtime, R"(
        local function save()
            local parts = {}
            for i = 1, 200 do parts[#parts + 1] = { i, tostring(i) } end
            return #parts
        end
        for moment = 1, 2000 do save() end
    )"), "A game script makes garbage on every moment");
    check(runtime.objects() < 45000, "A runtime collects its garbage without being asked to");
    const auto before = runtime.objects();
    check(run(runtime, R"(
        for moment = 1, 400 do
            local parts = {}
            for i = 1, 5000 do table.insert(parts, i) end
        end
    )"), "A game script fills one large table on every moment");
    check(runtime.objects() < before + 50, "Large tables are collected long before many tables are made");
    check(run(runtime, "second = require 'kept'") && runtime.global("first") == runtime.global("second") &&
              runtime.field(runtime.global("first"), std::string("word")) == Value(std::string("kept")),
          "Loaded modules survive the collection");
    check(runtime.field(held, std::string("word")) == Value(std::string("held")), "A value the host keeps survives the collection");
}

void halting() {
    Runtime runtime;
    std::string error;
    std::thread other([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        runtime.halt();
    });
    check(!runtime.execute("while true do pcall(function() while true do end end) end", error) && error == "halted", "An endless program can be halted");
    other.join();
}

void installation(const std::filesystem::path &directory) {
    if (!std::filesystem::exists(directory)) {
        std::puts("PAL2 configuration tests require a local installation. Synthetic Lua checks ran.");
        return;
    }
    auto archive = swiftpal::resource::SmodArchive::load(directory / "script_index.ssmod");
    check(archive.has_value(), "Open PAL2 script archive");
    if (!archive) return;
    static constexpr std::array names{
        "ScancodeDefine.lua", "Const.lua", "Define.lua", "Setting.lua", "TSW_Append.lua", "ACT_Append.lua",
        "Sound_Append.lua", "GameData_ACTDefine.lua", "GameData_MusicFiles.lua", "GameData_MapDetail.lua",
        "GameData_Char.lua", "GameData_NewGame.lua", "GameData_FunnelSetting.lua"};
    Runtime runtime;
    unsigned executed = 0;
    for (auto name : names) {
        bool found = false;
        for (std::size_t index = 0; index < archive->entries().size(); ++index) {
            if (archive->entries()[index].name != name) continue;
            found = true;
            std::string error;
            const auto bytes = archive->readDecoded(index,error);
            check(bytes.has_value(), "Decode Lua configuration record");
            if (bytes && runtime.execute(std::string_view(reinterpret_cast<const char *>(bytes->data()),bytes->size()),error)) {
                ++executed;
            } else {
                check(false, "Execute PAL2 configuration with our Lua runtime");
                std::fprintf(stderr, "%s: %s\n", name, error.c_str());
            }
        }
        check(found, "Required configuration script exists");
    }
    const auto game = runtime.global("GameData");
    const auto start = runtime.field(game, std::string("NewGame"));
    check(runtime.field(start, std::string("StartMapID")) == Value(501.0) &&
          runtime.field(start, std::string("Script")) == Value(147.0), "PAL2 new game configuration is interpreted from its script");
    runtime.setGlobal("log", runtime.function([](Runtime &, std::span<const Value>) -> std::vector<Value> { return {}; }));
    static constexpr std::array functionScripts{"GameData_cFunction.lua", "Function_Repository.lua", "OnEvent.lua", "OnEvent_Input.lua"};
    for (auto name : functionScripts) {
        for (std::size_t index = 0; index < archive->entries().size(); ++index) {
            if (archive->entries()[index].name != name) continue;
            std::string error;
            const auto bytes = archive->readDecoded(index, error);
            if (bytes && runtime.execute(std::string_view(reinterpret_cast<const char *>(bytes->data()), bytes->size()), name, error)) {
                ++executed;
            } else {
                check(false, "Execute PAL2 function script with our Lua runtime");
                std::fprintf(stderr, "%s: %s\n", name, error.c_str());
            }
        }
    }
    std::vector<Value> results;
    std::string error;
    check(runtime.call(runtime.field(game, std::string("Init")), {}, results, error), "Call GameData.Init");
    check(run(runtime, "SaveData.Char[3] = {x = 5, Name = 'A'}"), "Populate save data");
    check(runtime.call(runtime.field(game, std::string("SendAllSaveData")), {}, results, error) && results.size() == 1 &&
          std::get_if<std::string>(&results[0]) && std::get<std::string>(results[0]).starts_with("SaveData={\n"),
          "GameData.SendAllSaveData serializes progress");
    check(runtime.call(runtime.field(runtime.field(runtime.global("OnEvent"), std::string("SysInit")), 1.0), {}, results, error),
          "OnEvent.SysInit handlers are callable");
    std::printf("Executed %u PAL2 Lua scripts through our runtime.\n", executed);
}
}

void routines() {
    using swiftpal::lua::Routine;
    using Progress = Routine::Progress;
    Runtime runtime;
    std::string heard;
    runtime.setGlobal("wait", runtime.function([](Runtime &running, std::span<const Value>) -> std::vector<Value> {
        running.pause();
        return {};
    }));
    runtime.setGlobal("say", runtime.function([&](Runtime &running, std::span<const Value> arguments) -> std::vector<Value> {
        for (const auto &argument : arguments) heard += running.toString(argument);
        return {};
    }));
    const auto play = [&](std::string_view body, std::string &error, std::vector<Value> arguments = {}) {
        heard.clear();
        check(run(runtime, "function scene(n) " + std::string(body) + " end"), "A scene is read");
        Routine routine(runtime, runtime.global("scene"), arguments);
        int pauses = 0;
        std::size_t steps = 5000;
        Progress progress = routine.resume(steps);
        for (; progress == Progress::Paused && pauses < 50; ++pauses) {
            heard += '|';
            progress = routine.resume(steps);
        }
        error = routine.error();
        return progress;
    };
    std::string error;
    const auto hears = [&](std::string_view body, std::string_view wanted, const char *description) {
        check(play(body, error, {Value(3.0)}) == Progress::Finished && heard == wanted, description);
        if (heard != wanted || !error.empty()) std::fprintf(stderr, "  heard %s %s\n", heard.c_str(), error.c_str());
    };
    hears("say(1) wait() say(n) wait() say(2)", "1|3|2", "A routine goes on after a pause and keeps its arguments");
    hears("local function inner(a) say(a) wait() say(a+1) end inner(5) say('x') inner(7)", "5|6x7|8", "A pause inside a called function returns to its caller");
    hears("for i=1,3 do if i==2 then wait() else say(i) end say('.') end", "1.|.3.", "A pause inside a loop and a branch keeps both");
    hears("for i=3,1,-1 do say(i) wait() end for i=2,1 do say('no') end", "3|2|1|", "Loops count down and may be empty");
    hears("local i=0 while i<3 do i=i+1 if i==2 then break end wait() say(i) end say('e')", "|1e", "A break leaves only its loop");
    hears("local i=0 repeat i=i+1 say(i) wait() until i==2 repeat until true", "1|2|", "A repeated block runs before its condition");
    hears("for k,v in ipairs({'a','b'}) do say(k,v) wait() end", "1a|2b|", "A pause inside an iteration keeps the iterator");
    hears("local keep={} for i=1,2 do keep[i]=function() say(i) end wait() end keep[1]() keep[2]()", "||12", "Each round has its own local value");
    hears("do wait() if n==3 then return end end say('no')", "|", "A return ends the function from inside its blocks");
    hears("---[[ no block\n say(1) --[[ a block\n say(2) ]] say(3)", "13", "Three dashes before a bracket begin a comment of one line");
    check(play("local a=wait()", error) == Progress::Failed && error.find("stands alone") != std::string::npos, "A pause for a value is refused");
    check(play("local function inner() wait() end local a=inner()", error) == Progress::Failed, "A pause inside a function used for a value is refused");
    check(play("wait() missing()", error) == Progress::Failed && error.find("missing") != std::string::npos, "An error after a pause names its cause");
    check(run(runtime, "function helper(a) for i=1,2 do if i==a then wait() say('w') else say(i) end end say('h') end"), "A helper is read");
    hears("helper(1) if n==3 then helper(2) end say('e')", "|w2h1|whe", "A script pauses inside a function of its own, in a loop and a branch");
    for (const char *endless : {"\nwhile true do end", "\nlocal function inner() while true do end end local a=inner()", "\nwhile true do say('') end"}) {
        check(play(endless, error) == Progress::Failed && error.find(":2:") != std::string::npos && error.find("pause") != std::string::npos, "An endless loop ends with its line");
    }
    check(play("scene(n)", error) == Progress::Failed && error.find("overflow") != std::string::npos, "Endless calls are stopped");
    check(run(runtime, "say('ok')") && heard.ends_with("ok"), "The runtime goes on after a failed routine");

    heard.clear();
    check(run(runtime, "function first() say('a') wait() say('b') end function second() say('c') wait() say('d') end"), "Two scenes are read");
    Routine first(runtime, runtime.global("first"), {}), second(runtime, runtime.global("second"), {});
    std::size_t steps = 100;
    check(first.resume(steps) == Progress::Paused && second.resume(steps) == Progress::Paused && first.resume(steps) == Progress::Finished && second.resume(steps) == Progress::Finished && heard == "acbd",
          "Two routines take turns");
    check(first.resume(steps) == Progress::Finished, "A finished routine stays finished");
    Routine none(runtime, runtime.global("absent"), {});
    check(none.resume(steps) == Progress::Failed && !none.error().empty(), "A missing function is an error");

    runtime.collectGarbage();
    heard.clear();
    check(run(runtime, "function kept() local t={word='kept'} local f=function() return t.word end wait() say(f(), t.word) end"), "A scene with its own values is read");
    Routine keeping(runtime, runtime.global("kept"), {});
    check(keeping.resume(steps) == Progress::Paused, "The scene pauses");
    check(run(runtime, "for i=1,50000 do local t={} end"), "Much garbage is made while the scene waits");
    steps = 100;
    check(keeping.resume(steps) == Progress::Finished && heard == "keptkept", "Values of a paused routine are not collected");

    auto ending = std::make_unique<Runtime>();
    ending->setGlobal("wait", ending->function([](Runtime &running, std::span<const Value>) -> std::vector<Value> {
        running.pause();
        return {};
    }));
    check(run(*ending, "function waits() local t={} wait() end"), "A scene of a runtime that ends is read");
    Routine orphan(*ending, ending->global("waits"), {});
    steps = 100;
    check(orphan.resume(steps) == Progress::Paused, "The scene of that runtime pauses");
    ending.reset();
    check(orphan.resume(steps) == Progress::Failed && !orphan.error().empty(), "A routine whose runtime has ended fails instead of running on");
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    synthetic();
    language();
    modules();
    garbage();
    garbageWithoutAsking();
    halting();
    routines();
    installation(argv[1]);
    return failures == 0 ? 0 : 1;
}
