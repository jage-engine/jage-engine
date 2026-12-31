// A binary diff of executables and libraries in the manner of bsdiff (manual 28, "Code patches").
#include <algorithm>
#include <cstring>

#include "jage/assets/image.hpp"
#include "jage/build/build.hpp"

namespace jage::build {
namespace {

constexpr char kMagic[8] = {'J', 'A', 'G', 'E', 'B', 'D', 'F', '1'};

// Suffix array by prefix doubling, each round two counting sorts: O(n log n).
std::vector<std::int32_t> suffix_array(std::span<const std::uint8_t> s) {
    const std::size_t n = s.size();
    std::vector<std::int32_t> sa(n), rank(n), tmp(n);
    if (n == 0) return sa;
    auto ix = [](std::int32_t v) { return static_cast<std::size_t>(v); };
    std::vector<std::size_t> count(std::max<std::size_t>(256, n) + 1, 0);
    for (std::size_t i = 0; i < n; ++i) ++count[s[i] + 1u];
    for (std::size_t c = 1; c < 257; ++c) count[c] += count[c - 1];
    for (std::size_t i = 0; i < n; ++i) sa[count[s[i]]++] = static_cast<std::int32_t>(i);
    rank[ix(sa[0])] = 0;
    for (std::size_t i = 1; i < n; ++i) rank[ix(sa[i])] = rank[ix(sa[i - 1])] + (s[ix(sa[i])] != s[ix(sa[i - 1])] ? 1 : 0);
    for (std::size_t k = 1; ix(rank[ix(sa[n - 1])]) < n - 1; k <<= 1) {
        // by the second key: the suffixes without one first, then in the order of their second half
        std::size_t p = 0;
        for (std::size_t i = n > k ? n - k : 0; i < n; ++i) tmp[p++] = static_cast<std::int32_t>(i);
        for (std::size_t i = 0; i < n; ++i)
            if (ix(sa[i]) >= k) tmp[p++] = sa[i] - static_cast<std::int32_t>(k);
        // stable by the first key
        const std::size_t classes = ix(rank[ix(sa[n - 1])]) + 1;
        std::fill(count.begin(), count.begin() + static_cast<std::ptrdiff_t>(classes + 1), std::size_t{0});
        for (std::size_t i = 0; i < n; ++i) ++count[ix(rank[i]) + 1];
        for (std::size_t c = 1; c <= classes; ++c) count[c] += count[c - 1];
        for (std::size_t i = 0; i < n; ++i) sa[count[ix(rank[ix(tmp[i])])]++] = tmp[i];
        auto second = [&](std::int32_t i) { return ix(i) + k < n ? rank[ix(i) + k] : -1; };
        tmp[ix(sa[0])] = 0;
        for (std::size_t i = 1; i < n; ++i) {
            const std::int32_t a = sa[i - 1], b = sa[i];
            tmp[ix(b)] = tmp[ix(a)] + (rank[ix(a)] != rank[ix(b)] || second(a) != second(b) ? 1 : 0);
        }
        rank.swap(tmp);
    }
    return sa;
}

std::size_t match_length(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) {
    const std::size_t n = std::min(a.size(), b.size());
    std::size_t i = 0;
    while (i < n && a[i] == b[i]) ++i;
    return i;
}

// The longest match of `target` among the suffixes of `old`: its position and length.
std::size_t search(const std::vector<std::int32_t>& sa, std::span<const std::uint8_t> old, std::span<const std::uint8_t> target, std::size_t& pos) {
    std::size_t lo = 0, hi = sa.size() - 1;
    while (hi - lo >= 2) {
        const std::size_t mid = lo + (hi - lo) / 2;
        const std::span<const std::uint8_t> suffix = old.subspan(static_cast<std::size_t>(sa[mid]));
        const std::size_t n = std::min(suffix.size(), target.size());
        if (std::memcmp(suffix.data(), target.data(), n) < 0) lo = mid;
        else hi = mid;
    }
    const std::size_t a = match_length(old.subspan(static_cast<std::size_t>(sa[lo])), target), b = match_length(old.subspan(static_cast<std::size_t>(sa[hi])), target);
    pos = static_cast<std::size_t>(a > b ? sa[lo] : sa[hi]);
    return std::max(a, b);
}

void put64(std::vector<std::uint8_t>& out, std::uint64_t v) { for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
std::uint64_t get64(std::span<const std::uint8_t> b, std::size_t at) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(b[at + static_cast<std::size_t>(i)]) << (8 * i);
    return v;
}

}  // namespace

std::vector<std::uint8_t> binary_diff(std::span<const std::uint8_t> old, std::span<const std::uint8_t> next) {
    if (old.size() > 0x7fffffffu) return {};
    std::vector<std::uint8_t> ctrl, diff, extra;
    const std::vector<std::int32_t> sa = suffix_array(old);
    const std::int64_t oldsize = static_cast<std::int64_t>(old.size()), newsize = static_cast<std::int64_t>(next.size());
    auto o = [&](std::int64_t i) { return old[static_cast<std::size_t>(i)]; };
    auto nb = [&](std::int64_t i) { return next[static_cast<std::size_t>(i)]; };
    std::int64_t scan = 0, len = 0, pos = 0, lastscan = 0, lastpos = 0, lastoffset = 0;
    while (scan < newsize) {
        std::int64_t oldscore = 0;
        std::int64_t scsc = scan += len;
        for (; scan < newsize; ++scan) {
            std::size_t p = 0;
            len = old.empty() ? 0 : static_cast<std::int64_t>(search(sa, old, next.subspan(static_cast<std::size_t>(scan)), p));
            pos = static_cast<std::int64_t>(p);
            for (; scsc < scan + len; ++scsc)
                if (scsc + lastoffset < oldsize && o(scsc + lastoffset) == nb(scsc)) ++oldscore;
            if ((len == oldscore && len != 0) || len > oldscore + 8) break;
            if (scan + lastoffset < oldsize && o(scan + lastoffset) == nb(scan)) --oldscore;
        }
        if (len == oldscore && scan != newsize) continue;
        // extend the last match forward and this one backward, splitting any overlap where the bytes agree best
        std::int64_t s = 0, sf = 0, lenf = 0;
        for (std::int64_t i = 0; lastscan + i < scan && lastpos + i < oldsize;) {
            if (o(lastpos + i) == nb(lastscan + i)) ++s;
            ++i;
            if (s * 2 - i > sf * 2 - lenf) { sf = s; lenf = i; }
        }
        std::int64_t lenb = 0;
        if (scan < newsize) {
            std::int64_t sb = 0;
            s = 0;
            for (std::int64_t i = 1; scan >= lastscan + i && pos >= i; ++i) {
                if (o(pos - i) == nb(scan - i)) ++s;
                if (s * 2 - i > sb * 2 - lenb) { sb = s; lenb = i; }
            }
        }
        if (lastscan + lenf > scan - lenb) {
            const std::int64_t overlap = (lastscan + lenf) - (scan - lenb);
            std::int64_t ss = 0, lens = 0;
            s = 0;
            for (std::int64_t i = 0; i < overlap; ++i) {
                if (nb(lastscan + lenf - overlap + i) == o(lastpos + lenf - overlap + i)) ++s;
                if (nb(scan - lenb + i) == o(pos - lenb + i)) --s;
                if (s > ss) { ss = s; lens = i + 1; }
            }
            lenf += lens - overlap;
            lenb -= lens;
        }
        for (std::int64_t i = 0; i < lenf; ++i) diff.push_back(static_cast<std::uint8_t>(nb(lastscan + i) - o(lastpos + i)));
        const std::int64_t extra_len = (scan - lenb) - (lastscan + lenf);
        for (std::int64_t i = 0; i < extra_len; ++i) extra.push_back(nb(lastscan + lenf + i));
        put64(ctrl, static_cast<std::uint64_t>(lenf));
        put64(ctrl, static_cast<std::uint64_t>(extra_len));
        put64(ctrl, static_cast<std::uint64_t>((pos - lenb) - (lastpos + lenf)));
        lastscan = scan - lenb;
        lastpos = pos - lenb;
        lastoffset = pos - scan;
    }
    std::vector<std::uint8_t> out(kMagic, kMagic + 8);
    put64(out, static_cast<std::uint64_t>(newsize));
    for (const std::vector<std::uint8_t>* stream : {&ctrl, &diff, &extra}) {
        const std::vector<std::uint8_t> z = assets::zlib_deflate(*stream);
        put64(out, stream->size());
        put64(out, z.size());
        out.insert(out.end(), z.begin(), z.end());
    }
    return out;
}

bool binary_patch(std::span<const std::uint8_t> old, std::span<const std::uint8_t> patch, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    if (patch.size() < 16 || std::memcmp(patch.data(), kMagic, 8) != 0) { error = "not a JAGE binary diff"; return false; }
    const std::uint64_t newsize = get64(patch, 8);
    // nothing a diff names may outgrow what it can describe: the new file, its control records
    const std::uint64_t ceiling = std::uint64_t{1} << 32;
    if (newsize > ceiling) { error = "the binary diff names a file over 4 GiB"; return false; }
    std::vector<std::uint8_t> streams[3];
    std::size_t at = 16;
    for (std::vector<std::uint8_t>& s : streams) {
        if (at + 16 > patch.size()) { error = "the binary diff is cut short"; return false; }
        const std::uint64_t plain = get64(patch, at), packed = get64(patch, at + 8);
        at += 16;
        if (plain > ceiling * 3) { error = "a stream of the binary diff is too large"; return false; }
        if (packed > patch.size() - at || !assets::zlib_decompress(patch.subspan(at, static_cast<std::size_t>(packed)), s, error, static_cast<std::size_t>(plain)) || s.size() != plain) {
            error = "a stream of the binary diff does not inflate" + (error.empty() ? std::string() : ": " + error);
            return false;
        }
        at += static_cast<std::size_t>(packed);
    }
    const std::vector<std::uint8_t>& ctrl = streams[0];
    if (ctrl.size() % 24 != 0 || newsize > (std::uint64_t{1} << 40)) { error = "the binary diff's control stream is malformed"; return false; }
    if (newsize > streams[1].size() + streams[2].size()) { error = "the binary diff leaves the file short"; return false; }  // the new file is made of these two streams
    out.resize(static_cast<std::size_t>(newsize));
    std::uint64_t newpos = 0, diffpos = 0, extrapos = 0;
    std::int64_t oldpos = 0;
    for (std::size_t c = 0; c < ctrl.size(); c += 24) {
        const std::uint64_t x = get64(ctrl, c), y = get64(ctrl, c + 8);
        const std::int64_t z = static_cast<std::int64_t>(get64(ctrl, c + 16));
        if (x > newsize - newpos || x > streams[1].size() - diffpos) { error = "the binary diff copies past its end"; return false; }
        for (std::uint64_t i = 0; i < x; ++i) {
            const std::int64_t op = oldpos + static_cast<std::int64_t>(i);
            const std::uint8_t base = op >= 0 && static_cast<std::uint64_t>(op) < old.size() ? old[static_cast<std::size_t>(op)] : 0;
            out[static_cast<std::size_t>(newpos + i)] = static_cast<std::uint8_t>(base + streams[1][static_cast<std::size_t>(diffpos + i)]);
        }
        newpos += x;
        diffpos += x;
        oldpos += static_cast<std::int64_t>(x);
        if (y > newsize - newpos || y > streams[2].size() - extrapos) { error = "the binary diff adds past its end"; return false; }
        if (y != 0) std::memcpy(out.data() + newpos, streams[2].data() + extrapos, static_cast<std::size_t>(y));
        newpos += y;
        extrapos += y;
        const std::int64_t span = static_cast<std::int64_t>(old.size() + newsize);
        if (z > span || z < -span || oldpos > span || oldpos < -span) { error = "the binary diff seeks outside the old file"; return false; }
        oldpos += z;
    }
    if (newpos != newsize) { error = "the binary diff leaves the file short"; return false; }
    return true;
}

}  // namespace jage::build
