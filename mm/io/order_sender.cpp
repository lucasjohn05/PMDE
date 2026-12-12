#include "io/order_sender.h"

namespace mm::io {

OrderSender::OrderSender(KalshiRest& rest, LiveQueue& out, SenderOptions options)
    : rest_(rest),
      out_(out),
      opt_(options),
      bucket_(options.tokens_per_second, system_clock_ms()) {}

OrderSender::~OrderSender() { stop(); }

void OrderSender::start() {
    std::lock_guard lock(mu_);
    if (!thread_.joinable()) {
        thread_ = std::thread([this] { run(); });
    }
}

void OrderSender::stop() {
    {
        std::lock_guard lock(mu_);
        stopping_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

void OrderSender::submit(SendAction a) {
    std::unique_lock lock(mu_);
    cv_.wait(lock, [this] { return pending_.size() < opt_.capacity || stopping_; });
    pending_.push_back(std::move(a));
    cv_.notify_all();
}

void OrderSender::run() {
    for (;;) {
        SendAction a;
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, [this] { return !pending_.empty() || stopping_; });
            if (pending_.empty()) {
                return;  // stopping, and everything queued was sent
            }
            a = std::move(pending_.front());
            pending_.pop_front();
        }
        cv_.notify_all();  // room for a blocked submit
        bool stopping;
        {
            std::lock_guard lock(mu_);
            stopping = stopping_;
        }
        if (stopping && std::holds_alternative<SendPlace>(a)) {
            ++dropped_;
            continue;
        }
        send_one(a);
    }
}

void OrderSender::send_one(const SendAction& a) {
    const bool place = std::holds_alternative<SendPlace>(a);
    const std::int64_t cost = place ? opt_.create_cost : opt_.cancel_cost;
    for (TimeMs w; (w = bucket_.wait_ms(cost, system_clock_ms())) > 0;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(w));
    }
    bucket_.try_take(cost, system_clock_ms());

    if (place) {
        const PlaceOrder& o = std::get<SendPlace>(a).order;
        try {
            const OrderAccepted r = rest_.create_order(o);
            out_.push_control(
                SenderReport{exec_report(ExecKind::kAck, o.client_id, o.market, system_clock_ms()),
                             r.order_id, r.filled});
        } catch (const RestError& e) {
            if (e.status >= 400 && e.status < 500) {
                ExecReport rej =
                    exec_report(ExecKind::kReject, o.client_id, o.market, system_clock_ms());
                rej.reason = e.what();
                out_.push_control(SenderReport{rej, ""});
            } else {
                out_.push_control(SenderFatal{
                    "order " + o.client_id + " outcome unknown: " + e.what(), system_clock_ms()});
            }
        } catch (const std::logic_error& e) {
            // A read-only client or an order failing local validation: a
            // bug, never sent.
            out_.push_control(
                SenderFatal{std::string("order not sent: ") + e.what(), system_clock_ms()});
        } catch (const std::exception& e) {
            out_.push_control(SenderFatal{"order " + o.client_id + " outcome unknown: " + e.what(),
                                          system_clock_ms()});
        }
        return;
    }
    const SendCancel& c = std::get<SendCancel>(a);
    ExecReport r = exec_report(ExecKind::kCancelAck, c.client_id, c.market, 0);
    try {
        rest_.cancel_order(c.order_id, c.market);
    } catch (const RestError& e) {
        if (e.status != 404) {
            r.kind = ExecKind::kCancelReject;
            r.reason = e.what();
        }
    } catch (const std::exception& e) {
        r.kind = ExecKind::kCancelReject;
        r.reason = e.what();
    }
    r.ts = system_clock_ms();
    out_.push_control(SenderReport{r, c.order_id});
}

}  // namespace mm::io
