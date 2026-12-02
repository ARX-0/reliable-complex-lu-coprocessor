// Minimal hls::stream shim for building the C testbench OUTSIDE Vitis HLS.
// Only used when APT_INCLUDE is given to the Makefile (e.g. in CI).
// Implements the subset used by the design: read, write, empty, size.
#ifndef LUP_SHIM_HLS_STREAM_H
#define LUP_SHIM_HLS_STREAM_H
#include <queue>
#include <string>
namespace hls {
template <typename T, int DEPTH = 0>
class stream {
    std::queue<T> q_;
public:
    stream() {}
    explicit stream(const char *) {}
    explicit stream(const std::string &) {}
    stream(const stream &) = delete;
    stream &operator=(const stream &) = delete;
    void write(const T &v) { q_.push(v); }
    T read() { T v = q_.front(); q_.pop(); return v; }
    void read(T &v) { v = read(); }
    bool empty() const { return q_.empty(); }
    bool full() const { return false; }
    unsigned size() const { return (unsigned)q_.size(); }
    stream &operator<<(const T &v) { write(v); return *this; }
    stream &operator>>(T &v) { v = read(); return *this; }
};
} // namespace hls
#endif
