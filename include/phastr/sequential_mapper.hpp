#pragma once

/*
    Evaluates a phastr::function serialized on disk over a stream of keys
    sorted by signature, with resident memory independent of the number
    of keys.

    The function's storage is dominated by the seeds of its first level;
    the bucket of a key is a monotone function of its signature, so a
    stream of keys sorted by signature reads the seed array strictly left
    to right. The mapper therefore keeps resident only the function's
    header and its levels after the first one (whose total size shrinks
    geometrically), and streams the first-level seeds from the file
    through a constant-size window: keys bumped from the first level
    (~2%) are resolved immediately from the resident levels.

    The signature of a key is computable without the function's storage
    (`signature(key)`), so a caller can sort its keys -- e.g., with a
    bounded-memory external sort -- before ever touching the file.

    Usage:
        phastr::sequential_mapper<> m;
        m.open(path);                 // a file written by build_to_file,
                                      // or by essentials::save
        std::sort(keys.begin(), keys.end(), [&](auto a, auto b) {
            return m.signature(a) < m.signature(b);
        });
        for (auto key : keys) out.push_back(m.next(key));
        m.close();

    `next` must be called with nondecreasing signatures; the values
    returned are exactly those of function::operator() on the same keys.
*/

#include <fstream>

#include "function.hpp"

namespace phastr {

template <typename Hasher = default_hasher, typename SeedStore = byte_seeds>
struct sequential_mapper {
    static_assert(std::is_same_v<SeedStore, byte_seeds>,
                  "phastr: sequential_mapper currently supports the default byte_seeds storage");

    /* Opens a serialized function: everything but the first-level seeds
       is loaded; the seeds are streamed on demand. */
    void open(std::string const& path, uint64_t window_bytes = uint64_t(1) << 16) {
        m_in.open(path, std::ifstream::binary);
        if (!m_in.is_open()) {
            throw std::runtime_error("phastr: cannot open function file '" + path + "'");
        }
        essentials::generic_loader loader(m_in);
        loader.visit(m_seed);
        loader.visit(m_hasher);
        loader.visit(m_second_hasher);
        loader.visit(m_num_keys);
        loader.visit(m_layout_shift);
        loader.visit(m_default_shifts);
        loader.visit(m_fast_scale);
        loader.visit(m_params0);
        /* m_seeds0: byte_seeds::visit == visit(std::vector<uint8_t>):
           read the size, remember where the bytes start, skip them. */
        size_t num_seeds0 = 0;
        loader.visit(num_seeds0);
        m_num_seeds0 = num_seeds0;
        m_seeds0_begin = static_cast<uint64_t>(m_in.tellg());
        m_in.seekg(static_cast<std::streamoff>(m_seeds0_begin + m_num_seeds0), std::ios::beg);
        loader.visit(m_params);
        loader.visit(m_seeds);
        loader.visit(m_remap);

        m_window.assign(std::max<uint64_t>(window_bytes, 64), 0);
        m_window_begin = 0;
        m_window_size = 0;
        m_in.clear();
        m_in.seekg(static_cast<std::streamoff>(m_seeds0_begin), std::ios::beg);
        refill(0);
    }

    /* Opens a serialized function keeping total resident memory within
       `budget_bytes`: the levels after the first one must be resident
       (their total size shrinks geometrically: a few percent of the
       file), and the rest of the budget goes to the seeds window.
       Throws if the budget cannot accommodate the resident part plus a
       minimal window. The same budget used for a memory-bounded
       construction always suffices here, since the construction holds
       the same levels resident while building them. */
    void open_with_budget(std::string const& path, uint64_t budget_bytes) {
        open(path, 64); /* minimal window; measures the resident part */
        const uint64_t tail = resident_bytes() - m_window.size();
        constexpr uint64_t min_window = 4096;
        if (budget_bytes < tail + min_window) {
            close();
            throw std::runtime_error(
                "phastr: sequential_mapper budget too small: it must cover the function's "
                "levels after the first one (" +
                std::to_string(tail) + " bytes here) plus a minimal window");
        }
        const uint64_t window = std::min<uint64_t>(budget_bytes - tail, m_num_seeds0 + 1);
        m_window.assign(std::max<uint64_t>(window, min_window), 0);
        m_window_begin = 0;
        m_window_size = 0;
        m_in.clear();
        refill(0);
    }

    /* The resident memory of the mapper: the loaded header and levels
       after the first one, plus the seeds window. */
    uint64_t resident_bytes() const {
        return sizeof(*this) + m_params.size() * sizeof(level_params) + m_seeds.num_bits() / 8 +
               m_remap.num_bytes() + m_window.size();
    }

    void close() {
        if (m_in.is_open()) m_in.close();
        m_window.clear();
        m_window.shrink_to_fit();
    }

    uint64_t num_keys() const {
        return m_num_keys;
    }

    /* The signature of a key: keys must be fed to `next` in nondecreasing
       signature order. */
    template <typename Key>
    inline uint64_t signature(Key const& key) const {
        return m_hasher(key);
    }

    /* The value of the function on `key`, identical to
       function::operator()(key). */
    template <typename Key>
    inline uint64_t next(Key const& key) {
        const uint64_t h = m_hasher(key);
        const __uint128_t p = static_cast<__uint128_t>(h) * m_params0.buckets;
        const uint64_t b = static_cast<uint64_t>(p >> 64);
        const uint64_t s = seed0(b);
        if (s != 0) {
            return pos(m_params0, h, static_cast<uint64_t>(p), s, m_layout_shift,
                       static_cast<uint32_t>(m_params0.scale));
        }
        return slow(h, m_second_hasher(key));
    }

    /* Convenience: maps keys[0..n), sorted by signature, calling
       out(i, value) for each. */
    template <typename Iterator, typename Out>
    void map_sorted(Iterator keys, uint64_t n, Out&& out) {
        Iterator it = keys;
        for (uint64_t i = 0; i != n; ++i, ++it) out(i, next(*it));
    }

private:
    std::ifstream m_in;
    uint64_t m_seed = 0;
    Hasher m_hasher;
    Hasher m_second_hasher;
    uint64_t m_num_keys = 0;
    uint32_t m_layout_shift = DEFAULT_LAYOUT_SHIFT;
    uint8_t m_default_shifts = 0;
    uint8_t m_fast_scale = 0;
    level_params m_params0;
    std::vector<level_params> m_params;
    SeedStore m_seeds;
    bits::elias_fano<false, false> m_remap;

    uint64_t m_num_seeds0 = 0;
    uint64_t m_seeds0_begin = 0; /* byte offset of the seeds in the file */
    std::vector<uint8_t> m_window;
    uint64_t m_window_begin = 0; /* first bucket of the window */
    uint64_t m_window_size = 0;

    inline uint64_t seed0(uint64_t b) {
        if (b < m_window_begin) {
            throw std::runtime_error(
                "phastr: sequential_mapper keys must be sorted by signature");
        }
        if (b >= m_window_begin + m_window_size) refill(b);
        assert(b >= m_window_begin && b < m_window_begin + m_window_size);
        return m_window[b - m_window_begin];
    }

    void refill(uint64_t b) {
        if (b < m_window_begin) {
            throw std::runtime_error(
                "phastr: sequential_mapper keys must be sorted by signature");
        }
        m_window_begin = b;
        const uint64_t count =
            std::min<uint64_t>(m_window.size(), m_num_seeds0 - std::min(b, m_num_seeds0));
        if (count == 0) {
            throw std::runtime_error("phastr: bucket out of range (corrupt function file?)");
        }
        m_in.seekg(static_cast<std::streamoff>(m_seeds0_begin + b), std::ios::beg);
        m_in.read(reinterpret_cast<char*>(m_window.data()), static_cast<std::streamsize>(count));
        if (static_cast<uint64_t>(m_in.gcount()) != count) {
            throw std::runtime_error("phastr: truncated function file");
        }
        m_window_size = count;
    }

    /* The generic position computation of phastr::function (the
       specialized variants agree with it after the slice mask). */
    static inline uint64_t pos(level_params const& lv, uint64_t h, uint64_t lo, uint64_t s,
                               uint32_t layout_shift, uint32_t scale) {
        const uint64_t offset = (lo >> ((s << layout_shift) & 63)) + (s << scale);
        return mul_hi(h, lv.num_slices) + (offset & lv.l_mask);
    }

    /* Keys bumped from the first level, resolved from the resident
       levels: the replica of function::get_slow. */
    uint64_t slow(uint64_t h0, uint64_t second) const {
        for (auto const& lv : m_params) {
            const uint64_t h = level_sig(h0, second, lv.salt);
            const __uint128_t p = static_cast<__uint128_t>(h) * lv.buckets;
            const uint64_t s = m_seeds.get(lv.first_seed + static_cast<uint64_t>(p >> 64));
            if (s != 0) {
                const uint64_t position = pos(lv, h, static_cast<uint64_t>(p), s, m_layout_shift,
                                              static_cast<uint32_t>(lv.scale));
                return m_remap.access(lv.offset + position);
            }
        }
        return 0;
    }
};

}  // namespace phastr
