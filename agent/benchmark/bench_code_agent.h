#pragma once

#include "agentxx/agent/code_agent.h"
#include "asio/co_spawn.hpp"
#include "asio/detached.hpp"
#include "asio/io_context.hpp"
#include "bench_util.h"
#include "utilxx_base/env.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace agentxx {
namespace bench {

// ===========================================================================
// CodeAgent::init (cold) — graph engine compilation cost
// ===========================================================================

/// 冷启动: 每轮新建 io_context + CodeAgent, 只测量 `init()` 本身的耗时
/// - init() 不发起 HTTP 请求; 未配置 `AGENTXX_BENCH_LLM_BASE_URL` 时用一个占位地址,
///   需要真实模型配置时通过环境变量提供 (仅作为配置值, 不会被访问)
inline void benchCodeAgentInit() {
    std::cout << "\n=== CodeAgent::init Benchmarks ===" << std::endl;

    std::string baseUrl
        = utilxx_base::ApplicationEnv::instance().getOr("AGENTXX_BENCH_LLM_BASE_URL", "");
    const std::string apiKey
        = utilxx_base::ApplicationEnv::instance().getOr("AGENTXX_BENCH_LLM_API_KEY", "EMPTY");
    std::string modelName
        = utilxx_base::ApplicationEnv::instance().getOr("AGENTXX_BENCH_LLM_MODEL_NAME", "Agentxx");

    if (baseUrl.empty()) {
        // init() 不发请求, 占位地址足够
        baseUrl   = "http://127.0.0.1:1";
        modelName = "bench-sim";
        std::cout << "  [INFO] no AGENTXX_BENCH_LLM_BASE_URL; init() makes no request, using a "
                     "placeholder address"
                  << std::endl;
    }

    auto agentConfig             = std::make_shared<agentxx::agent::AgentConfig>();
    agentConfig->model.baseUrl   = baseUrl;
    agentConfig->model.apiKey    = apiKey;
    agentConfig->model.modelName = modelName;

    constexpr size_t    iterations = 10;
    std::vector<double> durations;
    durations.reserve(iterations);

    for (size_t i = 0; i < iterations; ++i) {
        asio::io_context          ioCtx;
        agentxx::agent::CodeAgent agent(agentConfig);

        asio::co_spawn(
            ioCtx,
            [&]() -> asio::awaitable<void> {
                auto start = std::chrono::high_resolution_clock::now();
                co_await agent.init();
                auto   end = std::chrono::high_resolution_clock::now();
                double ns  = std::chrono::duration<double, std::nano>(end - start).count();
                durations.push_back(ns);
            },
            asio::detached
        );

        ioCtx.run();
    }

    if (durations.empty()) {
        return;
    }

    double total_ns = 0;
    double min_ns   = durations[0];
    double max_ns   = durations[0];
    for (auto d : durations) {
        total_ns += d;
        if (d < min_ns) {
            min_ns = d;
        }
        if (d > max_ns) {
            max_ns = d;
        }
    }
    double mean_ns = total_ns / static_cast<double>(durations.size());

    double variance = 0;
    for (auto d : durations) {
        double diff  = d - mean_ns;
        variance    += diff * diff;
    }
    double stddev_ns = std::sqrt(variance / static_cast<double>(durations.size()));

    std::sort(durations.begin(), durations.end());
    double median_ns = durations[durations.size() / 2];

    BenchResult r;
    r.name       = "CodeAgent::init [graph engine compilation]";
    r.iterations = durations.size();
    r.total_ns   = total_ns;
    r.mean_ns    = mean_ns;
    r.min_ns     = min_ns;
    r.max_ns     = max_ns;
    r.stddev_ns  = stddev_ns;
    r.median_ns  = median_ns;
    BenchReporter::instance().addResult(r);
    printResult(r);
}

} // namespace bench
} // namespace agentxx
