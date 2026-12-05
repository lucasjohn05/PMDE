#pragma once

#include <nlohmann/json.hpp>
#include <ostream>

namespace mm::log {

// Writes one JSON object per line and flushes it, so a crash loses at most
// the line being written.
class JsonlWriter {
  public:
    explicit JsonlWriter(std::ostream& out) : out_(out) {}

    void write(const nlohmann::json& j) {
        out_ << j.dump() << '\n';
        out_.flush();
    }

  private:
    std::ostream& out_;
};

}  // namespace mm::log
