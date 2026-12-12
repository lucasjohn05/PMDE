// ioc_probe: settles open question Q17 before any live alert order. Sends
// ONE immediate-or-cancel buy of 1 YES at 1c on a market whose best YES
// ask is above 1c, so it cannot fill and must be cancelled at once, then
// prints Kalshi's create response and checks that nothing rests.
//
//   ioc_probe --market TICKER --send-one-order
//   ioc_probe --market TICKER --check    (read-only: resting orders, position)
//
// Run only when the user says go (2026-12-12). Without --send-one-order it
// prints the order it would send and stops. Needs KALSHI_KEY_ID and
// KALSHI_KEY_PATH.

#include <iostream>

#include "app/alert_feed.h"
#include "app/args.h"
#include "io/kalshi_rest.h"

int main(int argc, char** argv) {
    using namespace mm;
    try {
        const app::Args args(argc, argv, {"market"}, {"send-one-order", "check"});
        PlaceOrder o;
        o.market = args.require("market");
        o.client_id = "probe" + std::to_string(io::system_clock_ms() / 1000);
        o.side = Side::kBuy;
        o.price = kTick;  // 1c
        o.size = 1;
        o.take = true;
        // Resting orders on the event and the position in the market: true
        // if nothing rests.
        const auto report = [&](io::KalshiRest& rest) {
            const auto resting = rest.resting_orders(app::event_of_market(o.market));
            std::cout << "resting orders on the event: " << resting.size() << "\n";
            for (const auto& r : resting) {
                std::cout << "  resting " << r.order_id << " " << r.client_order_id << "\n";
            }
            bool held = false;
            for (const auto& p : rest.positions()) {
                if (p.market == o.market) {
                    held = true;
                    std::cout << "position on " << p.market << ": " << p.position << " centi\n";
                }
            }
            if (!held) {
                std::cout << "no position on " << o.market << "\n";
            }
            return resting.empty();
        };
        const bool check = args.flag("check");
        if (!check) {
            std::cout << "order: " << io::KalshiRest::order_body(o).dump() << "\n";
        }
        if (!check && !args.flag("send-one-order")) {
            std::cout << "not sent (add --send-one-order)\n";
            return 0;
        }
        const auto creds = io::credentials_from_env();
        if (!creds) {
            throw std::runtime_error("set KALSHI_KEY_ID and KALSHI_KEY_PATH");
        }
        if (check) {  // read-only: no order is sent
            io::KalshiRest rest(io::kProductionRestUrl, io::Signer(*creds),
                                io::OrderPermission::kReadOnly);
            return report(rest) ? 0 : 1;
        }
        io::KalshiRest rest(io::kProductionRestUrl, io::Signer(*creds),
                            io::OrderPermission::kAllowOrders);
        const io::OrderAccepted r = rest.create_order(o);
        std::cout << "response: " << rest.last_create_response().dump() << "\n";
        std::cout << "filled_centi " << r.filled << ", remaining_centi " << r.remaining << "\n";
        const bool none_resting = report(rest);
        return r.filled == 0 && none_resting ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << "ioc_probe: " << e.what() << "\n";
        return 2;
    }
}
