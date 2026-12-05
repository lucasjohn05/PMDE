#pragma once

// The live order path: a thread with its own REST connection that sends
// creates and cancels in order and reports each outcome to the strategy
// thread through the LiveQueue. Only mm_live with --dry-run off builds
// one, and only with a KalshiRest allowed to send orders.
//
// Outcomes:
//   create accepted          -> ack, with Kalshi's order id
//   create refused (4xx)     -> reject
//   create unknown (timeout, transport error, 5xx): the order may or may
//     not rest -> SenderFatal, and the strategy kills itself
//   cancel accepted          -> cancel ack
//   cancel 404               -> cancel ack: no such resting order, so nothing
//                               more can fill (open-questions Q12)
//   cancel failed otherwise  -> cancel reject; the strategy cancels again
//
// Writes wait for Kalshi's rate limit (io/rate_limit.h) here, never in the
// strategy thread. submit() blocks when the sender's own queue is full:
// it is downstream of the book, and an order must not be dropped.

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <variant>

#include "io/kalshi_rest.h"
#include "io/live_events.h"
#include "io/rate_limit.h"

namespace mm::io {

struct SendPlace {
    PlaceOrder order;
};
struct SendCancel {
    std::string client_id;
    std::string order_id;
    std::string market;
};
using SendAction = std::variant<SendPlace, SendCancel>;

struct SenderOptions {
    std::size_t capacity = 256;
    std::int64_t tokens_per_second = 100;  // Kalshi Basic tier write budget
    std::int64_t create_cost = 10;
    std::int64_t cancel_cost = 2;
};

class OrderSender {
  public:
    OrderSender(KalshiRest& rest, LiveQueue& out, SenderOptions options = {});
    ~OrderSender();
    OrderSender(const OrderSender&) = delete;
    OrderSender& operator=(const OrderSender&) = delete;

    void start();
    // Sends the cancels still queued, drops the orders still queued (with
    // the strategy stopping, nothing would manage them), then joins.
    void stop();
    void submit(SendAction a);

    // One action, synchronously, on the calling thread (the thread loop
    // and tests use it).
    void send_one(const SendAction& a);

    // Orders dropped, unsent, by stop().
    std::size_t dropped() const { return dropped_; }

  private:
    void run();
    std::size_t dropped_ = 0;

    KalshiRest& rest_;
    LiveQueue& out_;
    const SenderOptions opt_;
    TokenBucket bucket_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<SendAction> pending_;
    bool stopping_ = false;
    std::thread thread_;
};

}  // namespace mm::io
