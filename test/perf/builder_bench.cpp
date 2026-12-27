//
// Benchmarks for DNS wire-format QueryBuilder.
// =============================================================================

#include <string_view>

#include <benchmark/benchmark.h>

#include "infrastructure/dns/codec/builder.h"
#include "infrastructure/dns/codec/types.h"

// =============================================================================
// QueryBuilder — simple single-question query
// =============================================================================

static void BM_QueryBuilderSingle(benchmark::State& state) {
    for (auto _ : state) {
        auto packet =
            dns::QueryBuilder::with_random_id().value().add_question("example.com", dns::RecordType::A).build();
        benchmark::DoNotOptimize(packet);
    }
}

BENCHMARK(BM_QueryBuilderSingle);

// =============================================================================
// QueryBuilder — multiple questions
// =============================================================================

static void BM_QueryBuilderMultiQuestion(benchmark::State& state) {
    for (auto _ : state) {
        auto packet = dns::QueryBuilder::with_random_id()
                          .value()
                          .add_question("example.com", dns::RecordType::A)
                          .add_question("example.com", dns::RecordType::AAAA)
                          .build();
        benchmark::DoNotOptimize(packet);
    }
}

BENCHMARK(BM_QueryBuilderMultiQuestion);

// =============================================================================
// QueryBuilder — with EDNS0
// =============================================================================

static void BM_QueryBuilderWithEdns(benchmark::State& state) {
    for (auto _ : state) {
        auto packet = dns::QueryBuilder::with_random_id()
                          .value()
                          .add_question("example.com", dns::RecordType::A)
                          .add_edns(1232, 0, true)
                          .build();
        benchmark::DoNotOptimize(packet);
    }
}

BENCHMARK(BM_QueryBuilderWithEdns);

// =============================================================================
// QueryBuilder — long domain name
// =============================================================================

static void BM_QueryBuilderLongName(benchmark::State& state) {
    constexpr std::string_view long_name =
        "a-very-long-subdomain-name.that-exceeds-the-typical-length."
        "example-with-many-labels.example.com";
    for (auto _ : state) {
        auto packet = dns::QueryBuilder::with_random_id().value().add_question(long_name, dns::RecordType::TXT).build();
        benchmark::DoNotOptimize(packet);
    }
}

BENCHMARK(BM_QueryBuilderLongName);

// =============================================================================
// QueryBuilder — full custom configuration
// =============================================================================

static void BM_QueryBuilderFullConfig(benchmark::State& state) {
    for (auto _ : state) {
        auto packet = dns::QueryBuilder::with_random_id()
                          .value()
                          .id(0x1234)
                          .rd(true)
                          .add_question("www.example.com", dns::RecordType::A)
                          .add_question("www.example.com", dns::RecordType::AAAA)
                          .add_edns(4096, 0, true)
                          .build();
        benchmark::DoNotOptimize(packet);
    }
}

BENCHMARK(BM_QueryBuilderFullConfig);
