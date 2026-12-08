#include "counter_backend.hpp"
#include <iostream>

using namespace monobridge;
template <class T> T require(Result<T> result) {
    if (!result) throw std::runtime_error(std::string(error_code_name(result.error().code)) + " - " + result.error().message);
    return std::move(result).value();
}
int main() {
    try {
        auto runtime = require(Runtime::connect(counter_sample::backend()));
        auto scope = require(runtime.create_scope());
        auto lane = require(runtime.create_lane("host-main"));
        auto add = require(runtime.bind<std::int32_t(std::int32_t)>(scope, lane, counter_sample::name("Add")));
        auto task = require(runtime.submit(add, 7));
        const auto pumped = require(runtime.pump(lane));
        auto result = task.poll();
        if (!result) throw std::runtime_error("task result is pending");
        std::cout << "operation=" << task.operation_id() << " result=" << require(std::move(*result))
                  << " executed=" << pumped.executed << '\n';
        auto stopped = runtime.stop();
        if (!stopped.completed()) throw std::runtime_error("shutdown incomplete");
        std::cout << "shutdown=completed events=" << stopped.snapshot().events.size() << '\n';
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << exception.what() << '\n';
        return 1;
    }
}
