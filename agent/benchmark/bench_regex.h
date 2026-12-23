#pragma once

#include "bench_report.h"
#include "utilxx/regex.h"
#include <memory>
#include <string>
#include <vector>

namespace agentxx {
namespace bench {

inline void benchRegex(BenchReporter& reporter) {
    std::cout << "\n=== XXRegex Benchmarks ===" << std::endl;

    {
        auto r = runBench(reporter, "XXRegex::createRegex [single simple pattern]", 1000, [&]() {
            auto re = utilxx::XXRegex::createRegex("hello");
            (void)re;
        });
        printResult(r);
    }

    {
        auto r = runBench(reporter, "XXRegex::createRegex [single complex pattern]", 1000, [&]() {
            auto re = utilxx::XXRegex::createRegex("\\d+\\.\\d+");
            (void)re;
        });
        printResult(r);
    }

    {
        std::vector<std::string> patterns
            = {"hello", "world", "foo", "bar", "baz", "\\d+", "[a-z]+", "test", "abc", "xyz"};
        auto r = runBench(reporter, "XXRegex::createRegex [10 patterns]", 500, [&]() {
            auto re = utilxx::XXRegex::createRegex(patterns);
            (void)re;
        });
        printResult(r);
    }

    {
        auto        re = utilxx::XXRegex::createRegex("hello");
        std::string text;
        for (int i = 0; i < 10000; ++i) {
            text += "hello world this is a test ";
        }

        auto r = runBench(reporter, "XXRegex::match [single pattern, 250KB text]", 100, [&]() {
            std::vector<utilxx::XXRegexMatchResult> results;
            re->match(text, results);
            (void)results;
        });
        printResult(r);
    }

    {
        auto        re = utilxx::XXRegex::createRegex("\\d+");
        std::string text;
        for (int i = 0; i < 10000; ++i) {
            text += "abc123def456ghi789jkl";
        }

        auto r = runBench(reporter, "XXRegex::match [\\d+ pattern, 200KB text]", 100, [&]() {
            std::vector<utilxx::XXRegexMatchResult> results;
            re->match(text, results);
            (void)results;
        });
        printResult(r);
    }

    {
        std::vector<std::string> patterns = {"hello", "world", "\\d+", "[a-z]+"};
        auto                     re       = utilxx::XXRegex::createRegex(patterns);
        std::string              text;
        for (int i = 0; i < 10000; ++i) {
            text += "hello world 123 abc ";
        }

        auto r = runBench(reporter, "XXRegex::match [4 patterns, 200KB text]", 100, [&]() {
            std::vector<utilxx::XXRegexMatchResult> results;
            re->match(text, results);
            (void)results;
        });
        printResult(r);
    }

    {
        auto        re = utilxx::XXRegex::createRegex("hello");
        std::string text;
        for (int i = 0; i < 10000; ++i) {
            text += "hello world this is a test ";
        }

        auto r = runBench(reporter, "XXRegex::remove [single pattern, 250KB text]", 100, [&]() {
            std::vector<utilxx::XXRegexMatchResult> results;
            auto                                    result = re->remove(text, results);
            (void)result;
        });
        printResult(r);
    }

    {
        auto        re = utilxx::XXRegex::createRegex("\\d+");
        std::string text;
        for (int i = 0; i < 10000; ++i) {
            text += "abc123def456ghi789jkl";
        }

        auto r = runBench(reporter, "XXRegex::remove [\\d+ pattern, 200KB text]", 100, [&]() {
            std::vector<utilxx::XXRegexMatchResult> results;
            auto                                    result = re->remove(text, results);
            (void)result;
        });
        printResult(r);
    }

    {
        auto        re = utilxx::XXRegex::createRegex("hello");
        std::string text;
        for (int i = 0; i < 10000; ++i) {
            text += "hello world this is a test ";
        }

        auto r = runBench(reporter, "XXRegex::replace [single pattern, 250KB text]", 100, [&]() {
            std::vector<utilxx::XXRegexMatchResult> results;
            auto                                    result = re->replace(text, "HI", results);
            (void)result;
        });
        printResult(r);
    }

    {
        auto        re = utilxx::XXRegex::createRegex("\\d+");
        std::string text;
        for (int i = 0; i < 10000; ++i) {
            text += "abc123def456ghi789jkl";
        }

        auto r = runBench(reporter, "XXRegex::replace [\\d+ pattern, 200KB text]", 100, [&]() {
            std::vector<utilxx::XXRegexMatchResult> results;
            auto                                    result = re->replace(text, "NUM", results);
            (void)result;
        });
        printResult(r);
    }

    {
        auto        re = utilxx::XXRegex::createRegex("hello");
        std::string text;
        for (int i = 0; i < 100000; ++i) {
            text += "no match here just regular text ";
        }

        auto r = runBench(reporter, "XXRegex::match [no match, 3MB text]", 20, [&]() {
            std::vector<utilxx::XXRegexMatchResult> results;
            re->match(text, results);
            (void)results;
        });
        printResult(r);
    }

    {
        auto re = utilxx::XXRegex::createRegex("hello", utilxx::XXRegex::defHSFlags_onlyContains);
        std::string text;
        for (int i = 0; i < 10000; ++i) {
            text += "hello world this is a test ";
        }

        auto r = runBench(reporter, "XXRegex::match [onlyContains, match at start, 250KB]", 500, [&]() {
            std::vector<utilxx::XXRegexMatchResult> results;
            re->match(text, results);
            (void)results;
        });
        printResult(r);
    }

    {
        auto re = utilxx::XXRegex::createRegex("hello", utilxx::XXRegex::defHSFlags_onlyContains);
        std::string text;
        for (int i = 0; i < 100000; ++i) {
            text += "no match here just regular text ";
        }

        auto r = runBench(reporter, "XXRegex::match [onlyContains, no match, 3MB]", 100, [&]() {
            std::vector<utilxx::XXRegexMatchResult> results;
            re->match(text, results);
            (void)results;
        });
        printResult(r);
    }

    {
        auto re = utilxx::XXRegex::createRegex("hello", utilxx::XXRegex::defHSFlags_onlyContains);
        std::string text;
        for (int i = 0; i < 99999; ++i) {
            text += "no match here just regular text ";
        }
        text += "hello at the very end";

        auto r = runBench(reporter, "XXRegex::match [onlyContains, match at end, 3MB]", 100, [&]() {
            std::vector<utilxx::XXRegexMatchResult> results;
            re->match(text, results);
            (void)results;
        });
        printResult(r);
    }

    {
        auto reNormal = utilxx::XXRegex::createRegex("hello");
        auto reOnlyContains
            = utilxx::XXRegex::createRegex("hello", utilxx::XXRegex::defHSFlags_onlyContains);
        std::string text;
        for (int i = 0; i < 10000; ++i) {
            text += "hello world this is a test ";
        }

        auto r1 = runBench(reporter, "XXRegex::match [normal vs onlyContains - normal, 250KB]", 200, [&]() {
            std::vector<utilxx::XXRegexMatchResult> results;
            reNormal->match(text, results);
            (void)results;
        });
        printResult(r1);

        auto r2 = runBench(reporter,
            "XXRegex::match [normal vs onlyContains - onlyContains, 250KB]",
            2000,
            [&]() {
                std::vector<utilxx::XXRegexMatchResult> results;
                reOnlyContains->match(text, results);
                (void)results;
            }
        );
        printResult(r2);
    }
}

} // namespace bench
} // namespace agentxx
