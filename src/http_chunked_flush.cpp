// Make flush() on a streamed HTTP reply reach the client.
//
// Seastar sends a streamed reply through a chunked-encoding sink that writes
// into the connection's 8 KB output buffer. That sink does not implement
// flush(), so our flush after each token stops there: tokens wait until the
// buffer fills or the reply ends, and a short reply arrives all at once.
//
// Seastar gives us no other way to reach that buffer. So the linker option
// --wrap (see CMakeLists.txt) redirects its calls to
// make_http_chunked_output_stream() to the function below, which adds the
// missing flush() around Seastar's own sink. Patching Seastar would work too,
// but only once every base image has been rebuilt.
//
// If a Seastar upgrade renames or changes the signature of that function, the
// link fails. Delete this file and the link options once Seastar's sink
// forwards flush() itself. test_streaming.py::test_05 checks the behaviour.

#include <memory>
#include <span>
#include <utility>

#include <seastar/core/future.hh>
#include <seastar/core/iostream.hh>
#include <seastar/core/temporary_buffer.hh>
#include <seastar/http/common.hh>

// seastar::http::internal::make_http_chunked_output_stream(output_stream<char>&)
#define SEASTAR_CHUNKED_STREAM \
    "_ZN7seastar4http8internal31make_http_chunked_output_streamERNS_13output_streamIcEE"

namespace ranvier {

seastar::output_stream<char> seastar_chunked_stream(
    seastar::output_stream<char>& out) __asm__("__real_" SEASTAR_CHUNKED_STREAM);
seastar::output_stream<char> flushing_chunked_stream(
    seastar::output_stream<char>& out) __asm__("__wrap_" SEASTAR_CHUNKED_STREAM);

namespace {

// Same as default_body_sink_buffer_size in Seastar's src/http/common.cc.
constexpr size_t kChunkBufferSize = 32000;

class FlushingChunkedSink final : public seastar::data_sink_impl {
public:
    explicit FlushingChunkedSink(seastar::output_stream<char>& out)
        : _out(out), _chunked(seastar_chunked_stream(out).detach()) {}

    seastar::future<> put(std::span<seastar::temporary_buffer<char>> data) override {
        return _chunked.put(data);
    }

    // The connection's stream batches flushes: this one is sent at the next
    // reactor poll, together with any others for the same connection.
    seastar::future<> flush() override { return _out.flush(); }

    seastar::future<> close() override { return _chunked.close(); }

private:
    seastar::output_stream<char>& _out;  // owned by the connection, which outlives the reply
    seastar::data_sink _chunked;
};

}  // namespace

seastar::output_stream<char> flushing_chunked_stream(seastar::output_stream<char>& out) {
    seastar::output_stream_options opts;
    opts.trim_to_size = true;
    return seastar::output_stream<char>(
        seastar::data_sink(std::make_unique<FlushingChunkedSink>(out)),
        kChunkBufferSize, opts);
}

}  // namespace ranvier
