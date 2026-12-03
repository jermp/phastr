#pragma once

/*
    A memory-bounded construction of a phastr::function.

    `build_to_file` builds the function on n keys and writes its
    serialization directly to a file, without ever holding in memory any
    object whose size grows with n: the records of the keys are kept in
    temporary files (as in build_in_external_memory), and, in addition,
    the seeds of the first level -- the only input-sized component of the
    function -- are streamed to disk as the sweep produces them, as are
    the holes of the first level and the values of the remapping. The
    file written is byte-identical to the one obtained by building the
    same function in memory (with the same configuration, number of
    sweep chunks included) and saving it with essentials::save, so it
    can be loaded or memory-mapped as usual.

    The resident memory is governed by `config.ram_gib`: the budget is
    M = max(1, ram_gib) GiB (a one-GiB floor spares every component a
    pathological minimum), and the record-writer buffers -- the largest
    resident -- are sized from it. When `config.sweep_chunks` is zero
    (the default), the level is swept in the maximum number of chunks,
    so that the per-chunk state sits at its geometry floor and the
    structure built is deterministic in the input -- in particular, it
    does NOT depend on the budget: the same keys and configuration give
    byte-identical files under any ram_gib. What remains resident
    besides the budgeted buffers is the sweep state of a few consecutive
    chunks, the streaming windows, and the levels after the first one,
    whose total size shrinks geometrically (their keys are the ~1%
    bumped from the first level): ~0.03 bytes per key, so the one-GiB
    floor covers inputs up to the order of 10^10 keys.

    The first level is swept one chunk at a time, in chunk order, with
    the gap between two consecutive chunks swept as soon as both are
    done: the inputs of every seed assignment (the keys of the bucket
    and the seeds of the neighboring buckets) are the same as in the
    parallel sweep, so the structure built is identical.

    Current limitations: SeedStore must be byte_seeds (the default), and
    the key records are always kept in temporary files (external_memory
    is implied).
*/

#include <cstdio>
#include <fstream>

#include "function.hpp"

namespace phastr {

namespace detail {

/* A small buffered appender of POD values to a binary file. */
template <typename T>
struct file_appender {
    void open(std::string const& filename, uint64_t buffer_values = 1 << 15) {
        m_filename = filename;
        m_buf.reserve(buffer_values);
        m_out.open(filename, std::ofstream::binary | std::ofstream::trunc);
        if (!m_out.is_open()) {
            throw std::runtime_error("phastr: cannot open tmp file '" + filename + "'");
        }
        m_count = 0;
    }
    void push(T const& v) {
        if (m_buf.size() == m_buf.capacity()) flush();
        m_buf.push_back(v);
        m_count += 1;
    }
    void push_many(T const* data, uint64_t n) {
        for (uint64_t i = 0; i != n; ++i) push(data[i]);
    }
    void finalize() {
        flush();
        m_out.close();
    }
    uint64_t count() const {
        return m_count;
    }
    std::string const& filename() const {
        return m_filename;
    }
    void remove_file() {
        if (m_out.is_open()) m_out.close();
        if (!m_filename.empty()) std::remove(m_filename.c_str());
    }

private:
    std::string m_filename;
    std::ofstream m_out;
    std::vector<T> m_buf;
    uint64_t m_count = 0;

    void flush() {
        if (m_buf.empty()) return;
        m_out.write(reinterpret_cast<char const*>(m_buf.data()),
                    static_cast<std::streamsize>(m_buf.size() * sizeof(T)));
        m_buf.clear();
    }
};

/* A small buffered forward reader of POD values from a binary file. */
template <typename T>
struct file_reader {
    void open(std::string const& filename, uint64_t buffer_values = 1 << 15) {
        m_buf.resize(std::max<uint64_t>(buffer_values, 1));
        m_in.open(filename, std::ifstream::binary);
        if (!m_in.is_open()) {
            throw std::runtime_error("phastr: cannot open tmp file '" + filename + "'");
        }
        m_pos = 0;
        m_size = 0;
        refill();
    }
    bool empty() const {
        return m_pos >= m_size;
    }
    T const& current() const {
        assert(!empty());
        return m_buf[m_pos];
    }
    void advance() {
        assert(!empty());
        m_pos += 1;
        if (m_pos >= m_size) refill();
    }
    T next() {
        T v = current();
        advance();
        return v;
    }
    void close() {
        if (m_in.is_open()) m_in.close();
    }

private:
    std::ifstream m_in;
    std::vector<T> m_buf;
    uint64_t m_pos = 0, m_size = 0;

    void refill() {
        m_pos = 0;
        m_in.read(reinterpret_cast<char*>(m_buf.data()),
                  static_cast<std::streamsize>(m_buf.size() * sizeof(T)));
        m_size = static_cast<uint64_t>(m_in.gcount()) / sizeof(T);
    }
};

/* An input iterator over the uint64_t values of a binary file, for
   bits::elias_fano::encode. */
struct file_u64_iterator {
    using iterator_category = std::input_iterator_tag;
    using value_type = uint64_t;
    using difference_type = std::ptrdiff_t;
    using pointer = uint64_t const*;
    using reference = uint64_t;

    std::shared_ptr<file_reader<uint64_t>> reader;

    explicit file_u64_iterator(std::string const& filename)
        : reader(std::make_shared<file_reader<uint64_t>>()) {
        reader->open(filename);
    }
    uint64_t operator*() const {
        return reader->current();
    }
    file_u64_iterator& operator++() {
        reader->advance();
        return *this;
    }
};

/*
    A drop-in replacement for shared_used_slots that accumulates marks in
    a sliding window of words and, as the frontier of the (serialized)
    sweeps advances, retires finalized words: counting their used slots
    and appending the index of every free slot in [0, m) to a file of
    holes. Marks never arrive below the frontier, because sweep marks
    slots at or above the (aligned) first slot of its bucket range, and
    the frontier is advanced only to the first slot of the next range to
    be swept.
*/
struct streaming_used_slots {
    streaming_used_slots(uint64_t m, std::string const& holes_filename)
        : m_m(m), m_num_words(ceil_div<uint64_t>(m, 64)) {
        m_holes.open(holes_filename);
        m_window.assign(1 << 12, 0);
    }

    /* The interface sweep writes through (single-threaded here). */
    inline void add(size_t w, uint64_t bits) {
        assert(w >= m_base);
        word(w - m_base) |= bits;
    }

    /* Retires all the words whose 64 slots lie strictly below
       `frontier_slot`. */
    void advance_frontier(uint64_t frontier_slot) {
        const uint64_t to_word = std::min<uint64_t>(frontier_slot / 64, m_num_words);
        while (m_base < to_word) retire_front();
    }

    /* Retires everything; returns the number of used slots seen. */
    uint64_t finish() {
        while (m_base < m_num_words) retire_front();
        m_holes.finalize();
        return m_used;
    }

    uint64_t num_holes() const {
        return m_holes.count();
    }

private:
    uint64_t m_m, m_num_words;
    uint64_t m_base = 0; /* index of the first word of the window */
    size_t m_start = 0;  /* its position in m_window */
    std::vector<uint64_t> m_window;
    uint64_t m_used = 0;
    file_appender<uint64_t> m_holes;

    void grow(size_t needed) {
        /* compact (drop the retired prefix), then grow if still needed */
        if (m_start != 0) {
            std::copy(m_window.begin() + m_start, m_window.end(), m_window.begin());
            std::fill(m_window.end() - m_start, m_window.end(), 0);
            m_start = 0;
        }
        if (needed > m_window.size()) m_window.resize(needed * 2, 0);
    }

    /* The storage of the logical word at index i from the window base. */
    inline uint64_t& word(size_t i) {
        if (m_start + i >= m_window.size()) grow(i + 1);
        return m_window[m_start + i];
    }

    void retire_front() {
        const uint64_t w = word(0);
        const uint64_t first_slot = m_base * 64;
        const uint64_t last_slot = std::min<uint64_t>(first_slot + 64, m_m);
        for (uint64_t p = first_slot; p != last_slot; ++p) {
            if ((w >> (p - first_slot)) & 1) {
                m_used += 1;
            } else {
                m_holes.push(p);
            }
        }
        word(0) = 0;
        m_start += 1;
        m_base += 1;
        if (m_start == m_window.size()) {
            std::fill(m_window.begin(), m_window.end(), 0);
            m_start = 0;
        }
    }
};

/*
    Sweeps the first level one chunk at a time, in chunk order, writing
    the seeds to `seeds_file` and the free slots to `used`. Replicates
    the chunk/gap schedule of sweep_level, so the structure is identical
    to the parallel sweep with the same number of chunks.
*/
template <typename SeedType, typename Source>
static void sweep_level0_streaming(Source const& sigs, geometry const& g,
                                   std::array<int64_t, 7> const& weights,
                                   file_appender<SeedType>& seeds_file,
                                   streaming_used_slots& used)  //
{
    const uint64_t nb = g.buckets;
    const uint64_t chunks = g.num_sweep_chunks();
    const rings rg = rings::make(g);
    const auto aligned_first_slot = [&](uint64_t b) {
        return (g.first_slice(b) >> (rg.log2_stride + 6)) << (rg.log2_stride + 6);
    };

    if (chunks == 1) {
        std::vector<SeedType> seeds(nb, 0);
        sweep<Source, SeedType, streaming_used_slots> sw(sigs, g, weights, 0, nb, seeds.data(),
                                                         used);
        const bool ok = sw.run(true);
        (void)ok;
        assert(ok);
        seeds_file.push_many(seeds.data(), nb);
        return;
    }

    const uint64_t gap = g.chunk_gap();
    std::vector<uint64_t> bounds(chunks + 1);
    for (uint64_t i = 0; i <= chunks; ++i) {
        bounds[i] = static_cast<uint64_t>(static_cast<__uint128_t>(i) * nb / chunks);
    }

    /* The window of seeds still needed: buckets [window_begin, nb). The
       seeds of the buckets around a gap are read when pre-marking, so a
       bucket's seed can be flushed only once the gap following its chunk
       has been swept. */
    std::vector<SeedType> window;
    uint64_t window_begin = 0;
    auto window_seed = [&](uint64_t b) -> SeedType& {
        /* every read falls in the already-sized part of the window: the
           pre-marked ranges lie inside the chunks swept just before */
        assert(b >= window_begin && b - window_begin < window.size());
        return window[b - window_begin];
    };
    auto flush_to = [&](uint64_t b) {
        assert(b >= window_begin);
        const size_t count = std::min<size_t>(b - window_begin, window.size());
        seeds_file.push_many(window.data(), count);
        if (b > window_begin + window.size()) {
            /* untouched buckets (possible only at the very end) are zero */
            for (uint64_t i = window_begin + window.size(); i != b; ++i)
                seeds_file.push(SeedType(0));
        }
        window.erase(window.begin(), window.begin() + count);
        window_begin = b;
    };

    auto run_range = [&](uint64_t lo, uint64_t hi, auto const& premark) {
        if (lo >= hi) return;
        const size_t base = lo - window_begin;
        if (base + (hi - lo) > window.size()) window.resize(base + (hi - lo), 0);
        sweep<Source, SeedType, streaming_used_slots> sw(sigs, g, weights, lo, hi,
                                                         window.data() + base, used);
        premark(sw);
        const bool ok = sw.run(true);
        (void)ok;
        assert(ok);
    };
    auto no_premark = [](auto&) {};

    /* chunk 0, then, for i = 1..chunks-1: chunk i, gap i-1. After gap
       i-1, every bucket below bounds[i] has its final seed, and every
       slot below the first slot of the remaining ranges is final. */
    run_range(bounds[0], bounds[1] - gap, no_premark);
    for (uint64_t i = 1; i != chunks; ++i) {
        const uint64_t chunk_hi = (i + 1 == chunks) ? bounds[i + 1] : bounds[i + 1] - gap;
        run_range(bounds[i], chunk_hi, no_premark);

        /* gap i-1, pre-marking the slots of the already-swept neighboring
           buckets (same ranges as sweep_level) */
        const uint64_t gap_lo = bounds[i] - gap;
        const uint64_t gap_hi = bounds[i];
        run_range(gap_lo, gap_hi, [&](auto& sw) {
            const uint64_t before = std::max(gap_lo >= gap ? gap_lo - gap : 0, bounds[i - 1]);
            const uint64_t after = std::min(gap_hi + gap, bounds[i + 1]);
            const uint64_t first = g.first_slice(gap_lo);
            parts_cache<Source> parts(sigs, before, after);
            auto mark = [&](uint64_t b) {
                parts.ensure(sigs, g, b);
                uint64_t const *kb, *ke;
                parts.keys(sigs, b, kb, ke);
                for (uint64_t const* x = kb; x != ke; ++x) {
                    const size_t s = static_cast<size_t>(window_seed(g.bucket(*x)));
                    if (s != 0) {
                        const uint64_t p = g.pos(*x, s);
                        if (p >= first) sw.set(p);
                    }
                }
            };
            for (uint64_t b = before; b != gap_lo; ++b) mark(b);
            for (uint64_t b = gap_hi; b != after; ++b) mark(b);
        });

        /* seeds below bounds[i] are final; slots below the first slot of
           the next range to be swept are final: after gap i-1, the
           remaining sweeps are chunk i+1 (at bounds[i+1]) and gap i (at
           bounds[i+1] - gap), so the earliest future range starts at
           bounds[i+1] - gap */
        flush_to(bounds[i]);
        if (i + 1 < chunks) used.advance_frontier(aligned_first_slot(bounds[i + 1] - gap));
    }
    flush_to(nb);
}

/*
    The budget accounting of build_to_file: conservative upper bounds, in
    bytes, on every resident component that grows with the input. The
    bounds are what turns the budget into a contract: build_to_file
    checks them -- upfront with an estimate of the bumped keys, and
    again, exactly, once the first level is swept -- and refuses rather
    than exceed the budget.

    The input-sized residents and their bounds (block = the number of
    records of a writer block, derived from the budget; P = 2^14
    first-level partitions; sizes include a 2x slack for vector growth):

    - block-reference tables of the on-disk record store, alive together
      with the writer buffers: one 16-byte entry per flushed block,
      <= 32 * (n / block + 2 * P) bytes (blocks only grow, so the count
      with the initial block size is an upper bound);
    - the parts window of the sweep: the records of a few consecutive
      store partitions, <= 4 * 16 * (n / P) bytes;
    - the levels after the first one, built in memory on the k keys
      bumped from the first level: seeds, occupancy, their own store
      tables, and the remapping Elias-Fano; bounded by bytes_for_tail(k)
      below, with the geometric sum of the later levels folded into a
      1.5x factor.
*/
struct budget_plan {
    uint64_t M = 0;              /* the budget, in bytes */
    uint64_t fixed_slack = 192 << 20; /* allocator slack, code, windows */
    uint64_t block_records = 0;
    uint64_t buffers_bytes = 0;  /* writer buffers at their maximum */

    static budget_plan make(build_configuration const& config) {
        budget_plan b;
        b.M = config.ram_budget_bytes();
        const uint64_t partitions = uint64_t(1) << MAX_LOG2_PARTITIONS;
        b.block_records = (b.M / 4) / (partitions * sizeof(record));
        b.buffers_bytes = 2 * b.block_records * partitions * sizeof(record); /* M/2 */
        return b;
    }

    uint64_t bytes_for_refs_and_parts(uint64_t n) const {
        const uint64_t partitions = uint64_t(1) << MAX_LOG2_PARTITIONS;
        const uint64_t refs = 32 * (n / std::max<uint64_t>(block_records, 1) + 2 * partitions);
        const uint64_t parts = 4 * sizeof(record) * (n / partitions + 1);
        return refs + parts;
    }

    static uint64_t bytes_for_tail(uint64_t bumped, uint64_t n) {
        if (bumped == 0) return 0;
        /* level 1 on k = bumped keys: 2-byte seeds (k / bucket_size with
           bucket_size >= 1), occupancy bitmap (k bits of slots, stored as
           words), its store tables, and the collect buffers; remapping:
           ~1.4 k values, EF at (3 + log2(n / values)) bits each. The 3/2
           factor folds in the geometrically smaller later levels. */
        const uint64_t level1 = 2 * bumped + bumped / 4 + 64 * (bumped / 4096 + 2);
        const uint64_t values = bumped + bumped / 2;
        uint64_t bits_per_value = 3;
        while ((values << bits_per_value) < n) bits_per_value += 1; /* ~3 + log2(n/values) */
        const uint64_t remap = (values * bits_per_value) / 8 + 1024;
        return (3 * (level1 + remap)) / 2;
    }

    /* Throws if phase A (records, sweep, collect: writer buffers +
       reference tables + parts window) cannot fit the budget. */
    void check_phase_a(uint64_t n) const {
        const uint64_t need = buffers_bytes + bytes_for_refs_and_parts(n) + fixed_slack;
        if (need > M) refuse(n, need);
    }

    /* Throws if phase B (the levels after the first one) cannot fit;
       `bumped` is exact after the first level, an estimate before. */
    void check_phase_b(uint64_t bumped, uint64_t n) const {
        const uint64_t need = bytes_for_tail(bumped, n) + fixed_slack;
        if (need > M) refuse(n, need);
    }

    [[noreturn]] void refuse(uint64_t n, uint64_t needed) const {
        /* the smallest sufficient budget, by doubling (block sizes grow
           with the budget, so the requirement shrinks as g grows) */
        double g = static_cast<double>(M) / static_cast<double>(uint64_t(1) << 30);
        for (int i = 0; i != 20; ++i) {
            g *= 2;
            build_configuration c;
            c.ram_gib = g;
            budget_plan larger = make(c);
            const uint64_t na = larger.buffers_bytes +
                                larger.bytes_for_refs_and_parts(n) + larger.fixed_slack;
            const uint64_t nb =
                bytes_for_tail(n / 50 + 1, n) + larger.fixed_slack; /* conservative bumped */
            if (na <= larger.M && nb <= larger.M) break;
        }
        throw std::runtime_error(
            "phastr: the memory budget (ram_gib) is too small for this input: " +
            std::to_string(needed >> 20) + " MiB needed against " + std::to_string(M >> 20) +
            " MiB; use ram_gib >= " + std::to_string(g));
    }
};

}  // namespace detail

/*
    Builds the function on n keys read (once) from a forward iterator and
    writes its serialization to `output_path`, with resident memory
    independent of n (see the comment at the top of this file). The file
    is byte-identical to essentials::save of the function built in memory
    with the same configuration (sweep chunks included): load it with
    essentials::load or essentials::mmap into a
    phastr::function<Hasher, SeedStore>, or feed it to a
    phastr::sequential_mapper.
*/
template <typename Hasher = default_hasher, typename SeedStore = byte_seeds, typename Iterator>
static void build_to_file(Iterator keys, uint64_t n, build_configuration const& config_in,
                          std::string const& output_path)  //
{
    static_assert(std::is_same_v<SeedStore, byte_seeds>,
                  "phastr: build_to_file currently supports the default byte_seeds storage");
    build_configuration config = config_in;
    config.external_memory = true;
    /* The maximum number of chunks: the geometry clamps it so that every
       chunk keeps at least 4096 buckets (and 64 gaps), so this pins the
       per-chunk state at its floor and makes the structure independent
       of the budget. An explicitly set value is honored (the structure
       depends on it). */
    if (config.sweep_chunks == 0) config.sweep_chunks = uint64_t(1) << 30;
    config.check();
    if (config.seed_bits > 8) {
        throw std::runtime_error("phastr: build_to_file requires seed_bits <= 8 (byte seeds)");
    }
    using SeedType = uint8_t;

    /* The budget M = max(1, ram_gib) GiB. The record-writer buffers are
       the largest resident: M/4 of blocks across the partitions, allowed
       to grow (fewer, larger blocks as the input grows) up to M/2. At
       the one-GiB floor these are exactly the writer's default sizes. */
    const detail::budget_plan plan = detail::budget_plan::make(config);
    const size_t block_records = static_cast<size_t>(plan.block_records);
    const size_t max_block_records = 2 * block_records;
    /* The budget is a contract: refuse upfront if the input-sized
       bookkeeping cannot fit (phase B is re-checked exactly once the
       number of bumped keys is known; the estimate here uses a
       bumped fraction of 2%, about twice the typical one). */
    plan.check_phase_a(n);
    plan.check_phase_b(n / 50 + 1, n);

    const uint64_t tmp_id =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    auto tmp_path = [&](char const* tag) {
        std::string dir = config.tmp_dir.empty() ? "." : config.tmp_dir;
        return dir + "/phastr.tmp." + std::to_string(tmp_id) + "." + tag + ".bin";
    };

    const Hasher hasher(config.seed);
    const Hasher second_hasher(config.seed ^ SECOND_HASH);

    /* ---- records of the keys, in temporary files (as in build) ---- */
    store_writer writer(sig_fn::level0(), MAX_LOG2_PARTITIONS, true, config.tmp_dir, n, 1);
    {
        store_buffers buffers(writer, n, block_records, max_block_records);
        Iterator it = keys;
        for (uint64_t i = 0; i != n; ++i, ++it) {
            record r;
            r.h = hasher(*it);
            r.second = second_hasher(*it);
            buffers.push_first_level(r);
        }
        buffers.finish();
    }
    store st = writer.finish(n);

    const std::array<int64_t, 7> weights = config.priority_weights();

    build_result res;
    res.num_keys = n;
    detail::file_appender<SeedType> seeds0_file;
    seeds0_file.open(tmp_path("seeds0"));
    detail::file_appender<uint64_t> remap_file;
    remap_file.open(tmp_path("remap"));
    uint64_t remap_back = 0;

    if (n == 0) {
        const geometry g = geometry::make(config, 0, 1, config.bucket_size);
        res.params0 = g.level();
        seeds0_file.push(0);
    } else {
        /* ---- level 0, streamed ---- */
        const geometry geom0 = geometry::make(config, n, n, config.bucket_size);
        res.params0 = geom0.level();
        detail::streaming_used_slots used(geom0.m, tmp_path("holes"));
        uint64_t num_holes = 0;
        detail::bumped_keys cur;
        {
            partitioned parts(st, geom0);
            detail::sweep_level0_streaming<SeedType>(parts, geom0, weights, seeds0_file, used);
            const uint64_t num_used = used.finish();
            num_holes = n - num_used;
            assert(num_holes == used.num_holes());
            detail::log_level(config, 0, n, num_holes);
            /* the exact re-check of phase B, now that the number of
               bumped keys is known */
            plan.check_phase_b(num_holes, n);
        }
        seeds0_file.finalize();

        /* ---- bumped keys of the first level: a partition-ordered co-scan
           of the seeds file (partitions are signature ranges, and the
           bucket is monotone in the signature, so each partition's buckets
           form a small window of the seeds file) ---- */
        {
            detail::file_reader<SeedType> seeds_in;
            seeds_in.open(seeds0_file.filename());
            uint64_t next_bucket = 0; /* first bucket not yet in `window` */
            std::vector<SeedType> window;
            uint64_t window_begin = 0;
            auto load_to = [&](uint64_t b_end) {
                while (next_bucket < std::min<uint64_t>(b_end, geom0.buckets)) {
                    window.push_back(seeds_in.next());
                    next_bucket += 1;
                }
            };
            auto seed_of = [&](uint64_t b) -> SeedType {
                assert(b >= window_begin && b - window_begin < window.size());
                return window[b - window_begin];
            };
            const uint64_t salt1 = level_salt(config.seed, 1, 0);
            std::vector<record> buf;
            if (num_holes <= LAST_LEVEL_THRESHOLD) {
                cur.last = true;
                for (size_t p = 0; p != st.num_partitions(); ++p) {
                    st.for_each(p, buf, [&](record const& r) {
                        const uint64_t b = geom0.bucket(r.h);
                        load_to(b + 1);
                        if (seed_of(b) == 0) cur.records.push_back(r);
                    });
                    /* drop the window below the smallest signature of the
                       next partition */
                    const uint64_t keep_from =
                        (p + 1 == st.num_partitions())
                            ? geom0.buckets
                            : geom0.bucket(static_cast<uint64_t>(p + 1)
                                           << (64 - st.log2_partitions));
                    if (keep_from > window_begin) {
                        const size_t drop =
                            std::min<size_t>(keep_from - window_begin, window.size());
                        window.erase(window.begin(), window.begin() + drop);
                        window_begin += drop;
                    }
                }
                assert(cur.records.size() == num_holes);
            } else {
                store_writer bumped_writer(sig_fn::salted(salt1), log2_partitions_for(num_holes),
                                           true, config.tmp_dir, 0, 1);
                store_buffers buffers(bumped_writer, uint64_t(-1), block_records,
                                      max_block_records);
                for (size_t p = 0; p != st.num_partitions(); ++p) {
                    st.for_each(p, buf, [&](record const& r) {
                        const uint64_t b = geom0.bucket(r.h);
                        load_to(b + 1);
                        if (seed_of(b) == 0) buffers.push(r);
                    });
                    const uint64_t keep_from =
                        (p + 1 == st.num_partitions())
                            ? geom0.buckets
                            : geom0.bucket(static_cast<uint64_t>(p + 1)
                                           << (64 - st.log2_partitions));
                    if (keep_from > window_begin) {
                        const size_t drop =
                            std::min<size_t>(keep_from - window_begin, window.size());
                        window.erase(window.begin(), window.begin() + drop);
                        window_begin += drop;
                    }
                }
                const uint64_t pushed = buffers.finish();
                (void)pushed;
                assert(pushed == num_holes);
                cur.st = bumped_writer.finish(num_holes);
            }
            seeds_in.close();
        }
        st = store{}; /* release the level-0 records */

        /* ---- the following levels: in memory, as in build_levels (their
           total size shrinks geometrically) ---- */
        std::vector<std::pair<std::vector<uint64_t>, uint64_t>> level_used;
        std::vector<std::pair<level_params, std::vector<uint16_t>>> levels;
        uint64_t offset = 0;
        while (true) {
            const uint64_t index = levels.size() + 1;
            level_params level;
            std::vector<uint16_t> seeds;
            std::vector<uint64_t> occupied;
            detail::bumped_keys next;
            uint64_t k, m;
            if (!cur.last) {
                store lst = std::move(cur.st);
                k = lst.len;
                const uint64_t salt = level_salt(config.seed, index, 0);
                const geometry g = geometry::make(config, k, k, config.bucket_size);
                if (index == 1 && detail::has_duplicates(lst, config.num_threads)) {
                    throw std::runtime_error("phastr: duplicate keys");
                }
                level_output<uint16_t> out =
                    detail::sweep_store<uint16_t>(lst, g, weights, config.num_threads);
                const uint64_t num_used = detail::popcount_words(out.occupied);
                if (k - num_used >= k) {
                    throw std::runtime_error(
                        "phastr: no bucket of a level could be placed: the expected bucket size "
                        "is too large for the slice length");
                }
                next = detail::collect_bumped(lst, g, out.seeds, k - num_used,
                                              level_salt(config.seed, index + 1, 0), config);
                level = g.level();
                level.salt = salt;
                seeds = std::move(out.seeds);
                occupied = std::move(out.occupied);
                m = g.m;
            } else {
                if (cur.records.empty()) break;
                k = cur.records.size();
                if (index == 1 && detail::has_duplicates(cur.records)) {
                    throw std::runtime_error("phastr: duplicate keys");
                }
                auto [last_params, out, last_m] =
                    detail::last_level(config, index, cur.records, weights);
                level = last_params;
                seeds = std::move(out.seeds);
                occupied = std::move(out.occupied);
                next.last = true;
                m = last_m;
            }
            detail::log_level(config, index, k, next.size());
            level.offset = offset;
            offset += m;
            levels.emplace_back(level, std::move(seeds));
            level_used.emplace_back(std::move(occupied), m);
            cur = std::move(next);
        }

        /* ---- the remapping, streaming the holes of the first level ---- */
        {
            detail::file_reader<uint64_t> holes_in;
            holes_in.open(tmp_path("holes"));
            uint64_t last_hole = 0;
            uint64_t consumed = 0;
            for (auto const& [occupied, m] : level_used) {
                for (uint64_t p = 0; p != m; ++p) {
                    if (is_occupied(occupied, p)) {
                        assert(!holes_in.empty());
                        last_hole = holes_in.next();
                        consumed += 1;
                    }
                    remap_file.push(last_hole);
                    remap_back = last_hole;
                }
            }
            (void)consumed;
            assert(consumed == num_holes);
            assert(holes_in.empty());
            holes_in.close();
        }
        std::remove(tmp_path("holes").c_str());

        /* seeds of the following levels, concatenated */
        res.params.reserve(levels.size());
        for (auto& [level, seeds] : levels) {
            level.first_seed = res.seeds.size();
            res.seeds.insert(res.seeds.end(), seeds.begin(), seeds.end());
            res.params.push_back(level);
        }
    }
    if (n == 0) seeds0_file.finalize();
    remap_file.finalize();

    /* ---- write the function file in the visit order of
       phastr::function, splicing the seeds of the first level from their
       temporary file ---- */
    {
        std::ofstream out(output_path, std::ofstream::binary | std::ofstream::trunc);
        if (!out.is_open()) {
            throw std::runtime_error("phastr: cannot open output file '" + output_path + "'");
        }
        essentials::generic_saver saver(out);
        uint64_t seed = config.seed;
        uint64_t num_keys = n;
        uint32_t layout_shift = 6 - config.log2_layouts;
        const bool default_layouts = layout_shift == DEFAULT_LAYOUT_SHIFT;
        uint8_t default_shifts = default_layouts && res.params0.scale == DEFAULT_SCALE;
        uint8_t fast_scale = default_layouts && res.params0.scale <= 3
                                 ? static_cast<uint8_t>(res.params0.scale + 1)
                                 : 0;
        saver.visit(seed);
        Hasher h1 = hasher, h2 = second_hasher;
        saver.visit(h1);
        saver.visit(h2);
        saver.visit(num_keys);
        saver.visit(layout_shift);
        saver.visit(default_shifts);
        saver.visit(fast_scale);
        saver.visit(res.params0);
        /* m_seeds0: byte_seeds::visit is visit(std::vector<uint8_t>) ==
           size_t + raw bytes; splice the bytes from the seeds file */
        {
            size_t count = static_cast<size_t>(seeds0_file.count());
            saver.visit(count);
            std::ifstream in(seeds0_file.filename(), std::ifstream::binary);
            if (!in.is_open()) throw std::runtime_error("phastr: cannot reopen seeds tmp file");
            char buf[1 << 16];
            while (in.good()) {
                in.read(buf, sizeof(buf));
                const std::streamsize got = in.gcount();
                if (got > 0) out.write(buf, got);
            }
        }
        saver.visit(res.params);
        SeedStore small_seeds;
        small_seeds.build(res.seeds, config.seed_bits);
        saver.visit(small_seeds);
        bits::elias_fano<false, false> remap;
        if (remap_file.count() != 0) {
            detail::file_u64_iterator it(remap_file.filename());
            remap.encode(it, remap_file.count(), remap_back);
        }
        saver.visit(remap);
        out.close();
    }
    seeds0_file.remove_file();
    remap_file.remove_file();
}

}  // namespace phastr
