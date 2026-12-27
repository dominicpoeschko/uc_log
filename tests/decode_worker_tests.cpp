// printer/DecodeWorker.hpp: items decoded in push order, barrier() waits for all of them, the destructor decodes
// what is still queued, push() blocks at the byte bound, an exception reaches the pushing thread.
#include "support/Check.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/DecodeWorker.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using Worker = uc_log::printer::DecodeWorker;

Worker::Item item(std::size_t   slot,
                  std::size_t   n,
                  unsigned char fill) {
    return Worker::Item{slot, std::vector<std::byte>(n, std::byte{fill}), false};
}

void inOrder() {
    std::vector<std::size_t> seen;   // touched only by the worker until barrier()
    {
        Worker w{[&](Worker::Item& i) {
            seen.push_back(i.slot);
            uc_log::printer::Clock::sleep_for(std::chrono::microseconds{i.slot % 3 == 0 ? 200 : 0});
            return !i.bytes.empty();
        }};
        for(std::size_t k = 0; k != 500; ++k) { w.push(item(k, k % 2, 0)); }
        w.barrier();
        CHECK(seen.size() == 500, "every item decoded by barrier()");
        bool ordered = true;
        for(std::size_t k = 0; k != seen.size(); ++k) { ordered = ordered && seen[k] == k; }
        CHECK(ordered, "in push order");
        CHECK(w.takePrinted(), "an item gave a line");
        CHECK(!w.takePrinted(), "taken once");
        w.push(item(500, 0, 0));
        w.barrier();
        CHECK(!w.takePrinted(), "an empty item gives no line");
    }
}

void destructorDecodesTheRest() {
    std::atomic<int> n{0};
    {
        Worker w{[&](Worker::Item&) {
            uc_log::printer::Clock::sleep_for(std::chrono::microseconds{100});
            ++n;
            return true;
        }};
        for(int k = 0; k != 200; ++k) { w.push(item(0, 8, 1)); }
    }   // no barrier: the destructor
    CHECK(n == 200, "the destructor decodes what is queued");
}

void boundedQueue() {
    std::atomic<bool>              release{false};
    std::atomic<int>               decoded{0};
    Worker                         w{[&](Worker::Item&) {
                 while(!release) {
                     uc_log::printer::Clock::sleep_for(std::chrono::milliseconds{1});
                 }
                 ++decoded;
                 return false;
                                     },
                                     1000};
    std::atomic<int>               pushed{0};
    uc_log::printer::Clock::Thread producer{[&]() {
        for(int k = 0; k != 10; ++k) {
            w.push(item(0, 400, 2));
            ++pushed;
        }
    }};
    uc_log::printer::Clock::sleep_for(std::chrono::milliseconds{50});
    // one item in the decode, at most 1000 bytes (+ the one that crossed the bound) queued: the producer waits
    CHECK(pushed < 10, "push waits at the byte bound");
    release = true;
    producer.join();
    w.barrier();
    CHECK(decoded == 10, "all decoded after the release");
}

void errorReachesThePusher() {
    Worker w{[](Worker::Item& i) -> bool {
        if(i.slot == 3) { throw std::runtime_error{"bad"}; }
        return false;
    }};
    // the next push() or barrier() after the decode threw rethrows it: which one depends on how far the worker got
    // (a push of slot 4 after slot 3's decode is the one), so every call counts
    int thrown = 0;
    for(std::size_t k = 0; k != 5; ++k) {
        try {
            w.push(item(k, 1, 0));
        } catch(std::runtime_error const&) { ++thrown; }
    }
    try {
        w.barrier();
    } catch(std::runtime_error const&) { ++thrown; }
    CHECK(thrown == 1, "push() or barrier() rethrows the decode's exception, once");
    bool again = false;
    try {
        w.barrier();
    } catch(std::runtime_error const&) { again = true; }
    CHECK(!again, "once");
}

// An item with `then` runs it on the worker once every item pushed before it is decoded, in place of a decode.
void thenBehindTheDecodes() {
    std::vector<std::size_t> seen;   // touched only by the worker until barrier()
    std::vector<std::size_t> atThen;
    {
        Worker w{[&](Worker::Item& i) {
            seen.push_back(i.slot);
            return true;
        }};
        for(std::size_t k = 0; k != 50; ++k) { w.push(item(k, 1, 0)); }
        w.push(Worker::Item{.slot = 0, .bytes = {}, .haltedRecently = false, .then = [&] {
                                atThen.push_back(seen.size());
                            }});
        w.push(item(50, 1, 0));
        w.barrier();
        CHECK(atThen.size() == 1 && atThen[0] == 50,
              "then: behind the 50 decodes pushed before it");
        CHECK(seen.size() == 51, "and not decoded itself");
    }
}
}   // namespace

int main(int    argc,
         char** argv) {
    // the decoder and the producers on the virtual clock: no check depends on how fast the machine runs
    uc_log::printer::VirtualTime const virtualTime;
    return uc_log::test::run(argc,
                             argv,
                             {
                               {                 "inOrder",                  inOrder},
                               {"destructorDecodesTheRest", destructorDecodesTheRest},
                               {            "boundedQueue",             boundedQueue},
                               {   "errorReachesThePusher",    errorReachesThePusher},
                               {    "thenBehindTheDecodes",     thenBehindTheDecodes},
    });
}
