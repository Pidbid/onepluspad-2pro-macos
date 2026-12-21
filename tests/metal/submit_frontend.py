# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the frontend's production decisions on Linux, replacing its OS/Metal endpoints."""
from pathlib import Path
import sys

# The frontend and bridge sources the build compiles.
NATIVE_METAL = Path('userland/metal/NativeMetal')


def frontend_source():
    return (NATIVE_METAL / 'NativeBridgeMetalFrontend.mm').read_text()


def between(source, start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]


def emit(src, out):
    parts = []
    add = parts.append
    add(between(src, 'struct EncodedWork', 'struct FrameAttribution').split('static ')[0])
    add(between(src, 'struct TraceRec', 'static_assert'))
    add(between(src, 'static bool diagOn()', 'static void tracePush('))
    add('static thread_local std::vector<TraceRec> records;')
    add('static void tracePush(const TraceRec &r){ if(traceWanted()) records.push_back(r); }')
    init = between(src, '@implementation NBCommandBuffer', '- (void)dealloc')
    add('void Buffer::create() {')
    add(between(init, 'traceNumber=++gFrameNumber', 'earlyEligible='))
    add('}')
    commit = between(src, '- (void)commit {', '// The runtime\'s half')
    add('void Buffer::commit() { auto &self=*this;')
    add(between(commit, 'self.committed=YES;', 'std::lock_guard').rsplit('{', 1)[0])
    add('}')
    for method in ['waitUntilCompleted', 'waitUntilScheduled']:
        body = between(src, '- (void)' + method + ' {', '\n}')
        add('void Buffer::' + method + '() { auto &self=*this;')
        add(body.split('{', 1)[1] + '\n}')
    completed = between(src, 'static void completed(void *context) {', '[commandBuffer finish];')
    add('void Buffer::complete() { auto *commandBuffer=this; CommitRecord r{}; uint64_t took=1;')
    add(between(completed, 'r.callbackUs=took;', 'if(r.work.passes>0'))
    add('}')
    add(between(src, 'static std::atomic<uint64_t> gAppCommits;', '// dump-cb-now\'s poll'))
    submit = between(src, 'void *context=(__bridge_retained void *)self;', 'if(capture && dumpAtPassEnd())')
    add('bool Buffer::dumpCapture() { auto &self=*this;')
    add(submit.split(';', 1)[1] + 'return capture; }')

    add(between(src, 'class EncodeBatch {', '// The thread signals'))
    add('static thread_local EncodeBatch batch;')
    add('template<class F> void encodeLaterRaw(F &&f) { batch.add(std::forward<F>(f)); }')
    add(between(src, 'template<class F> struct TracedEncodeCall', '// The display hold'))
    encode = between(src, '- (void)bytes:(const void *)bytes length:', '\n- (void)fence:')
    # Keep the async allocation, lambda capture, production wrappers and batch storage.
    # Only the Objective-C result message is mapped to its C++ test endpoint.
    encode = encode.split('what:"setBytes"];return;}', 1)[1]
    add('void Buffer::setBytes(const void *bytes, size_t length, uint64_t stride) { auto *self=this; unsigned stage=1,index=2;')
    add(encode.replace('[self check:', 'self->check(').replace(' what:"setBytes"]', ')'))
    (out / 'submit_frontend.inc').write_text('\n'.join(parts))


if __name__ == '__main__':
    emit(frontend_source(), Path(sys.argv[1]))
