#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <sys/resource.h>

#include "phastr/phastr.hpp"
#include "phastr/streaming_build.hpp"
#include "phastr/sequential_mapper.hpp"
#include "essentials.hpp"

static int failed = 0;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            ++failed;                                                                     \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " << #cond << "\n"; \
        }                                                                                 \
    } while (0)

static std::string read_file(std::string const& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static std::vector<uint64_t> distinct_keys(size_t n, unsigned seed = 42) {
    std::mt19937_64 rng(seed);
    std::set<uint64_t> uniq;
    while (uniq.size() < n) uniq.insert(rng());
    std::vector<uint64_t> keys(uniq.begin(), uniq.end());
    std::shuffle(keys.begin(), keys.end(), rng);
    return keys;
}

/* The classic build, serialized with essentials::save: the reference
   bytes that build_to_file must reproduce exactly. */
static std::string reference_bytes(std::vector<uint64_t> const& keys,
                                   phastr::build_configuration const& config) {
    phastr::function<> f;
    /* build_to_file defaults sweep_chunks to the maximum when it is
       zero; the reference build must see the same value, since the
       structure depends on it. */
    phastr::build_configuration ref = config;
    if (ref.sweep_chunks == 0) ref.sweep_chunks = uint64_t(1) << 30;
    f.build_in_external_memory(keys.begin(), keys.size(), ref);
    const std::string path = "tmp_test_streaming_ref.bin";
    essentials::save(f, path.c_str());
    std::string bytes = read_file(path);
    std::remove(path.c_str());
    return bytes;
}

/* Byte-identity of build_to_file against the classic build, then
   query equivalence of the loaded file and of the sequential mapper. */
static void check_streaming(std::vector<uint64_t> const& keys,
                            phastr::build_configuration config) {
    const std::string path = "tmp_test_streaming.bin";
    phastr::build_to_file(keys.begin(), keys.size(), config, path);

    /* 1. byte identity */
    CHECK(read_file(path) == reference_bytes(keys, config));

    /* 2. the file loads into a function that is an MPHF on the keys */
    phastr::function<> f;
    essentials::load(f, path.c_str());
    CHECK(f.num_keys() == keys.size());
    std::vector<bool> seen(keys.size(), false);
    bool mphf = true;
    for (auto key : keys) {
        const uint64_t v = f(key);
        if (v >= keys.size() || seen[v]) mphf = false;
        if (v < keys.size()) seen[v] = true;
    }
    CHECK(mphf);

    /* 3. the sequential mapper returns exactly the function's values on
       a signature-sorted stream */
    phastr::sequential_mapper<> mapper;
    mapper.open(path);
    CHECK(mapper.num_keys() == keys.size());
    std::vector<uint64_t> sorted = keys;
    std::sort(sorted.begin(), sorted.end(), [&](uint64_t a, uint64_t b) {
        return mapper.signature(a) < mapper.signature(b);
    });
    bool mapper_ok = true;
    for (auto key : sorted) {
        if (mapper.next(key) != f(key)) mapper_ok = false;
    }
    CHECK(mapper_ok);
    mapper.close();

    std::remove(path.c_str());
}

static void test_sizes() {
    for (size_t n : {0, 1, 2, 3, 10, 100, 1000, 4096, 4097, 100000, 300000}) {
        std::cout << "test_streaming sizes " << n << std::endl;
        phastr::build_configuration config;
        config.tmp_dir = ".";
        check_streaming(distinct_keys(n), config);
    }
}

static void test_chunks_and_threads() {
    /* The structure depends on the number of sweep chunks: identity must
       hold for every chunk count, and must not depend on the thread
       count of the classic build. */
    auto keys = distinct_keys(200000, 7);
    for (uint64_t chunks : {uint64_t(1), uint64_t(3), uint64_t(8), uint64_t(1) << 20}) {
        for (uint64_t threads : {uint64_t(1), uint64_t(3)}) {
            std::cout << "test_streaming chunks " << chunks << " threads " << threads << std::endl;
            phastr::build_configuration config;
            config.tmp_dir = ".";
            config.sweep_chunks = chunks;
            config.num_threads = threads;
            check_streaming(keys, config);
        }
    }
}

static void test_configurations() {
    auto keys = distinct_keys(100000, 11);
    for (uint32_t seed_bits : {4u, 8u}) {
        for (uint32_t log2_slice_len : {8u, 10u}) {
            std::cout << "test_streaming config seed_bits " << seed_bits << " slice "
                      << (1u << log2_slice_len) << std::endl;
            phastr::build_configuration config;
            config.tmp_dir = ".";
            config.seed_bits = seed_bits;
            config.log2_layouts = 2;
            config.log2_slice_len = log2_slice_len;
            config.bucket_size = std::min(4.25, (uint64_t(1) << log2_slice_len) / 8.0);
            config.sweep_chunks = 4;
            check_streaming(keys, config);
        }
    }
}

static void test_budget_invariance() {
    /* The budget sizes I/O buffers only: the file written must be
       byte-identical under every budget (including one below the floor,
       which clamps to 1 GiB). */
    std::cout << "test_streaming budget invariance" << std::endl;
    auto keys = distinct_keys(200000, 13);
    std::string reference;
    for (double gib : {0.1, 1.0, 4.0}) {
        phastr::build_configuration config;
        config.tmp_dir = ".";
        config.ram_gib = gib;
        const std::string path = "tmp_test_budget_inv.bin";
        phastr::build_to_file(keys.begin(), keys.size(), config, path);
        std::string bytes = read_file(path);
        std::remove(path.c_str());
        if (reference.empty()) {
            reference = std::move(bytes);
        } else {
            CHECK(bytes == reference);
        }
    }
}

static void test_budget_contract() {
    /* The budget is a contract: an input whose bookkeeping cannot fit
       the budget is refused upfront, before any work, with the minimal
       sufficient budget in the message. */
    std::cout << "test_streaming budget contract" << std::endl;
    std::vector<uint64_t> dummy = {1, 2, 3};
    phastr::build_configuration config;
    config.tmp_dir = ".";
    bool threw = false;
    std::string message;
    try {
        phastr::build_to_file(dummy.begin(), uint64_t(1) << 40, config, "tmp_never_written.bin");
    } catch (std::runtime_error const& e) {
        threw = true;
        message = e.what();
    }
    CHECK(threw);
    CHECK(message.find("ram_gib") != std::string::npos);
}

static void test_budget_and_order() {
    std::cout << "test_streaming budget and order" << std::endl;
    auto keys = distinct_keys(300000, 5);
    phastr::build_configuration config;
    config.tmp_dir = ".";
    config.sweep_chunks = 8;
    const std::string path = "tmp_test_budget.bin";
    phastr::build_to_file(keys.begin(), keys.size(), config, path);
    phastr::function<> f;
    essentials::load(f, path.c_str());

    std::vector<uint64_t> sorted = keys;
    {
        phastr::sequential_mapper<> m;
        m.open(path);
        std::sort(sorted.begin(), sorted.end(), [&](uint64_t a, uint64_t b) {
            return m.signature(a) < m.signature(b);
        });
        m.close();
    }

    /* 1. a generous budget: values identical, residency within budget */
    {
        phastr::sequential_mapper<> m;
        const uint64_t budget = 1 << 20; /* 1 MiB */
        m.open_with_budget(path, budget);
        CHECK(m.resident_bytes() <= budget);
        bool ok = true;
        for (auto key : sorted) {
            if (m.next(key) != f(key)) ok = false;
        }
        CHECK(ok);
        m.close();
    }
    /* 2. a budget below the resident tail: must throw */
    {
        phastr::sequential_mapper<> m;
        bool threw = false;
        try {
            m.open_with_budget(path, 16);
        } catch (std::runtime_error const&) { threw = true; }
        CHECK(threw);
    }
    /* 3. keys out of signature order: must throw once the window has
       advanced past their bucket (use a tiny window to force it) */
    {
        phastr::sequential_mapper<> m;
        m.open(path, 64);
        bool threw = false;
        try {
            m.next(sorted.back());
            m.next(sorted.front());
        } catch (std::runtime_error const&) { threw = true; }
        CHECK(threw);
        m.close();
    }
    std::remove(path.c_str());
}

static void test_larger() {
    std::cout << "test_streaming larger (2M keys)" << std::endl;
    phastr::build_configuration config;
    config.tmp_dir = ".";
    config.sweep_chunks = uint64_t(1) << 20; /* chunk size at its floor */
    check_streaming(distinct_keys(2000000, 3), config);

    rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    std::cout << "peak RSS of the whole test process: " << usage.ru_maxrss / 1024 << " MiB"
              << std::endl;
}

int main() {
    test_sizes();
    test_chunks_and_threads();
    test_configurations();
    test_budget_invariance();
    test_budget_contract();
    test_budget_and_order();
    test_larger();
    if (failed != 0) {
        std::cerr << failed << " CHECKS FAILED" << std::endl;
        return 1;
    }
    std::cout << "EVERYTHING OK!" << std::endl;
    return 0;
}
