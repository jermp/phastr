/*
    Example: building a phastr::function within a memory budget, and
    evaluating it over a large key set without ever holding the function
    in memory.

    The two new APIs are:

    - phastr::build_to_file(keys, n, config, path): builds the function
      and writes its serialization to `path`, with resident memory
      independent of n (key records, first-level seeds, holes and
      remapping values are all spilled to temporary files under
      config.tmp_dir). Pass a large config.sweep_chunks so that the
      number of sweep chunks scales with the input and the per-chunk
      state stays bounded. The file is byte-identical to
      essentials::save of the same function built in memory.

    - phastr::sequential_mapper: evaluates a serialized function over a
      stream of keys sorted by signature, streaming the first-level
      seeds from the file through a constant-size window; only the
      header and the (geometrically small) following levels are
      resident. Signatures are computable without the function, so the
      keys can be sorted before ever touching the file.

    Together they close the loop for memory-bounded pipelines: the
    function is never resident, neither while it is built nor while it
    is evaluated.
*/

#include <algorithm>
#include <iostream>
#include <random>
#include <vector>

#include <sys/resource.h>

#include "phastr/phastr.hpp"
#include "phastr/streaming_build.hpp"
#include "phastr/sequential_mapper.hpp"

static double peak_rss_mib() {
    rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_maxrss) / 1024.0;
}

/* A forward iterator generating n distinct keys without storing them:
   the build reads its keys once, so no key vector is needed at all. */
struct key_generator {
    uint64_t i = 0;
    uint64_t operator*() const {
        return i * 0x9E3779B97F4A7C15ULL; /* odd multiplier: a bijection */
    }
    key_generator& operator++() {
        ++i;
        return *this;
    }
};

int main(int argc, char** argv) {
    const uint64_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 10'000'000;

    phastr::build_configuration config;
    config.tmp_dir = ".";
    config.verbose = true;
    /* A large value: the number of chunks is clamped so that each chunk
       keeps at least 4096 buckets (and 64 gaps), so this makes the
       per-chunk state as small as the geometry allows. */
    config.sweep_chunks = uint64_t(1) << 20;

    const std::string path = "example_function.bin";
    std::cout << "building on " << n << " keys (streamed from a generator; no key vector)..."
              << std::endl;
    phastr::build_to_file(key_generator{}, n, config, path);
    std::cout << "built; peak RSS of the build: " << peak_rss_mib() << " MiB" << std::endl;

    /* For the mapping demo we materialize the keys (the RSS printed at
       the end therefore includes this vector: n * 8 bytes). A real
       memory-bounded pipeline would sort its keys with a bounded
       external sort instead. */
    std::vector<uint64_t> keys(n);
    std::mt19937_64 rng(0);
    for (uint64_t i = 0; i != n; ++i) keys[i] = i * 0x9E3779B97F4A7C15ULL;
    std::shuffle(keys.begin(), keys.end(), rng);

    /* Evaluate the function over all keys with the sequential mapper:
       sort by signature (the signature needs no access to the function
       file), then one co-scan. */
    phastr::sequential_mapper<> mapper;
    mapper.open(path);
    std::sort(keys.begin(), keys.end(), [&](uint64_t a, uint64_t b) {
        return mapper.signature(a) < mapper.signature(b);
    });

    uint64_t xor_all = 0, sum = 0;
    for (auto key : keys) {
        const uint64_t v = mapper.next(key);
        xor_all ^= v;
        sum += v;
    }
    mapper.close();

    /* A quick sanity check that the values are a permutation of [0, n):
       the sum must match; (the test suite checks exactness against the
       loaded function). */
    const bool sum_ok = sum == (n == 0 ? 0 : n * (n - 1) / 2);
    std::cout << "mapped " << n << " keys; sum check: " << (sum_ok ? "ok" : "WRONG")
              << " (xor " << xor_all << ")" << std::endl;
    std::cout << "peak RSS (including the demo key vector): " << peak_rss_mib()
              << " MiB" << std::endl;

    std::remove(path.c_str());
    return sum_ok ? 0 : 1;
}
