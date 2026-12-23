#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace swiftpal::lua {

struct TableReference {
    std::size_t index;
    bool operator==(const TableReference &) const = default;
};

struct FunctionReference {
    std::size_t index;
    bool operator==(const FunctionReference &) const = default;
};

using Key = std::variant<bool, double, std::string>;
using Value = std::variant<std::monostate, bool, double, std::string, TableReference, FunctionReference>;

bool truthy(const Value &value);

class Runtime {
public:
    using Native = std::function<std::vector<Value>(Runtime &, std::span<const Value>)>;
    using Loader = std::function<std::optional<std::string>(std::string_view name)>;

    struct Place {
        std::string chunk;
        int line = 0;
    };

    Runtime();
    ~Runtime();
    Runtime(Runtime &&) noexcept;
    Runtime &operator=(Runtime &&) noexcept;
    Runtime(const Runtime &) = delete;
    Runtime &operator=(const Runtime &) = delete;

    bool execute(std::string_view source, std::string &error);
    bool execute(std::string_view source, std::string_view chunkName, std::string &error);
    bool call(const Value &function, std::span<const Value> arguments, std::vector<Value> &results, std::string &error);

    Value global(std::string_view name) const;
    void setGlobal(std::string_view name, Value value);
    Value field(const Value &table, const Key &key) const;
    void setField(const Value &table, const Key &key, Value value);
    std::vector<std::pair<Key, Value>> entries(const Value &table) const;
    Value newTable();
    Value function(Native native);
    std::string toString(const Value &value) const;
    void setPrint(std::function<void(std::string_view)> print);
    void setLoader(Loader loader);
    void collectGarbage();
    void keep(Value value);
    std::size_t objects() const;
    void halt();
    [[noreturn]] void quit();
    std::vector<Place> places() const;
    const std::vector<Place> &trace() const;

    [[noreturn]] static void raise(std::string message);
    void pause();

    struct State;

private:
    friend class Routine;

    std::unique_ptr<State> state_;
};

class Routine {
public:
    enum class Progress { Paused, Finished, Failed };

    Routine(Runtime &runtime, const Value &function, std::span<const Value> arguments);
    ~Routine();
    Routine(Routine &&) noexcept;
    Routine &operator=(Routine &&) noexcept;
    Routine(const Routine &) = delete;
    Routine &operator=(const Routine &) = delete;

    Progress resume(std::size_t &steps);
    const std::string &error() const;

private:
    struct Run;

    std::unique_ptr<Run> run_;
};

}
