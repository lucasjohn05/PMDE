// kalshi_check: read-only checks against Kalshi. Sends no orders: its
// client is built read-only, which makes order calls throw before any
// request.
//
//   kalshi_check [--env prod|demo] [--event KXAAAGASD-26DEC05]
//
// With --event, lists the event's markets and its series' fees (public, no
// credentials), exactly as mm_live reads them at startup. With
// KALSHI_KEY_ID and KALSHI_KEY_PATH set, also prints the balance and open
// positions, which proves the key and the request signing work. Never
// prints the key id or path.

#include <cstdio>
#include <iostream>

#include "app/args.h"
#include "io/kalshi_rest.h"
#include "io/rfc3339.h"
#include "io/series_fees.h"

int main(int argc, char** argv) {
    using namespace mm;
    try {
        const app::Args args(argc, argv, {"env", "event"}, {});
        const std::string env = args.get("env").value_or("prod");
        if (env != "prod" && env != "demo") {
            throw std::invalid_argument("--env must be prod or demo");
        }
        const char* url = env == "prod" ? io::kProductionRestUrl : io::kDemoRestUrl;
        std::optional<io::Signer> signer;
        if (auto creds = io::credentials_from_env()) {
            signer.emplace(std::move(*creds));
        }
        const bool authed = signer.has_value();
        io::KalshiRest rest(url, std::move(signer), io::OrderPermission::kReadOnly);
        std::cout << "kalshi_check: " << url << "\n";

        if (auto event = args.get("event")) {
            const auto markets = rest.event_markets(*event);
            std::cout << *event << ": " << markets.size() << " markets\n";
            for (const auto& m : markets) {
                std::printf("  %-28s %-8s strike %d.%04d  %-10s close %s%s%s\n", m.ticker.c_str(),
                            m.strike_type.c_str(), m.strike / 10000, m.strike % 10000,
                            m.status.c_str(), io::format_rfc3339_ms(m.close_ms).c_str(),
                            m.result.empty() ? "" : "  result ", m.result.c_str());
            }
            const std::string series = rest.event(*event).value("series_ticker", "");
            const io::SeriesFees fees = io::series_fees_from_json(rest.series(series));
            std::cout << "fees: " << io::describe(fees) << "\n";
            io::check_fee_changes(rest.series_fee_changes(series), rest.event_fee_changes(*event),
                                  io::system_clock_ms(),
                                  markets.empty() ? 0 : markets.front().close_ms);
            std::cout << "fee changes: none scheduled before the close, no event override\n";
        }
        if (!authed) {
            std::cout << "no credentials (KALSHI_KEY_ID, KALSHI_KEY_PATH): skipping balance and "
                         "positions\n";
            return 0;
        }
        const auto b = rest.balance();
        std::printf("balance: $%lld.%02lld\n", static_cast<long long>(b.cash / 10000),
                    static_cast<long long>(b.cash % 10000 / 100));
        const auto positions = rest.positions();
        std::cout << "positions: " << positions.size() << "\n";
        for (const auto& p : positions) {
            std::printf("  %-28s %+.2f\n", p.market.c_str(), static_cast<double>(p.position) / 100);
        }
        return 0;
    } catch (const io::RestError& e) {
        std::cerr << "kalshi_check: " << e.what() << "\n";
        return 1;
    } catch (const std::exception& e) {
        std::cerr << "kalshi_check: " << e.what() << "\n";
        return 2;
    }
}
