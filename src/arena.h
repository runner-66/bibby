/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 runner-66
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

// Memory for one source, in one block.
//
// bibby_create works out how much memory a source needs by running init once in counting mode,
// allocates exactly that with a non-throwing malloc, and runs init again carving every buffer
// out of the block. So allocation failure is a NULL return in every build, with or without
// exceptions, and a host can ask for the size up front (bibby_memory_size).
//
// Vec and Vec2 are the buffers the engine uses. While an Arena is current (see ArenaScope) they
// take their memory from it. Without one (the FFT in the unit tests) they use malloc.

#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <utility>

namespace bibby {

struct Arena {
    char *base = nullptr;  // carving mode: the block
    size_t cap = 0, used = 0;
    char *scratch = nullptr;  // counting mode: every buffer aliases this, nothing is stored in it
    size_t scratchCap = 0;
    bool counting = false;
    bool failed = false;  // a buffer did not fit

    // aliasBytes: in counting mode, how much of the buffer is ever touched (all rows of a Vec2 share one)
    void *take(size_t bytes, size_t aliasBytes)
    {
        used = (used + 63) & ~(size_t)63;  // cache line aligned
        const size_t at = used;
        used += bytes;
        if (counting) {
            if (aliasBytes > scratchCap) failed = true;
            return scratch;
        }
        if (used > cap) {
            failed = true;
            return base;
        }
        return base + at;
    }
};

inline thread_local Arena *g_arena = nullptr;

struct ArenaScope {
    Arena *prev;
    explicit ArenaScope(Arena *a) : prev(g_arena) { g_arena = a; }
    ArenaScope(const ArenaScope &) = delete;
    ArenaScope &operator=(const ArenaScope &) = delete;
    ArenaScope(ArenaScope &&) = delete;
    ArenaScope &operator=(ArenaScope &&) = delete;
    ~ArenaScope() { g_arena = prev; }
};

// A fixed size buffer. assign() sizes it once, in init.
template <class T> class Vec {
  public:
    Vec() = default;
    Vec(const Vec &) = delete;
    Vec &operator=(const Vec &) = delete;
    Vec(Vec &&) = delete;
    Vec &operator=(Vec &&) = delete;
    ~Vec()
    {
        if (heap_) std::free(static_cast<void *>(p_));
    }
    void assign(size_t n, T v = T(), size_t aliased = (size_t)-1)
    {
        if (!p_ || n > n_) {
            if (heap_) std::free(static_cast<void *>(p_));
            take(n, std::min(n, aliased));
        }
        n_ = n;
        if (!g_arena || !g_arena->counting) std::fill(p_, p_ + n, v);
    }
    void resize(size_t n) { assign(n); }
    void swap(Vec &o) noexcept
    {
        std::swap(p_, o.p_);
        std::swap(n_, o.n_);
        std::swap(heap_, o.heap_);
    }
    T *data() { return p_; }
    const T *data() const { return p_; }
    size_t size() const { return n_; }
    T *begin() { return p_; }
    T *end() { return p_ + n_; }
    const T *begin() const { return p_; }
    const T *end() const { return p_ + n_; }
    T &operator[](size_t i) { return p_[i]; }
    const T &operator[](size_t i) const { return p_[i]; }

  private:
    void take(size_t n, size_t aliased)
    {
        if (g_arena) {
            p_ = (T *)g_arena->take(n * sizeof(T), aliased * sizeof(T));
            heap_ = false;
        } else {
            p_ = (T *)std::malloc(std::max<size_t>(n, 1) * sizeof(T));
            heap_ = true;
            if (!p_) std::abort();  // only reached outside the engine (unit tests)
        }
    }
    T *p_ = nullptr;
    size_t n_ = 0;
    bool heap_ = false;
};

template <class T> struct Row {
    T *p;
    size_t n;
    T *data() const { return p; }
    size_t size() const { return n; }
    T *begin() const { return p; }
    T *end() const { return p + n; }
    T &operator[](size_t i) const { return p[i]; }
};

// rows x cols buffers, each row contiguous
template <class T> class Vec2 {
  public:
    void assign(size_t rows, size_t cols, T v = T())
    {
        // Counting mode: all rows alias the first one, so the scratch only has to hold one row
        buf_.assign(rows * cols, v, cols);
        rows_ = rows;
        cols_ = cols;
        stride_ = g_arena && g_arena->counting ? 0 : cols;
    }
    Row<T> operator[](size_t r) { return Row<T>{buf_.data() + r * stride_, cols_}; }
    Row<const T> operator[](size_t r) const { return Row<const T>{buf_.data() + r * stride_, cols_}; }
    size_t size() const { return rows_; }
    void swap(Vec2 &o) noexcept
    {
        buf_.swap(o.buf_);
        std::swap(rows_, o.rows_);
        std::swap(cols_, o.cols_);
        std::swap(stride_, o.stride_);
    }

  private:
    Vec<T> buf_;
    size_t rows_ = 0, cols_ = 0, stride_ = 0;
};

}  // namespace bibby
