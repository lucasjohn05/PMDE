#pragma once

#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace mm::app {

// A minimal "--name value" / "--flag" parser: the apps take a handful of
// options and the dependency list has no room for a CLI library.
class Args {
  public:
    // `options` take a value, `flags` do not; anything else is an error.
    Args(int argc, char** argv, const std::vector<std::string>& options,
         const std::vector<std::string>& flags) {
        for (int i = 1; i < argc; ++i) {
            std::string a = argv[i];
            if (a.rfind("--", 0) != 0) {
                throw std::invalid_argument("unexpected argument: " + a);
            }
            a = a.substr(2);
            const bool is_flag = contains(flags, a);
            if (!is_flag && !contains(options, a)) {
                throw std::invalid_argument("unknown option --" + a);
            }
            if (is_flag) {
                values_[a] = "1";
            } else if (i + 1 < argc) {
                values_[a] = argv[++i];
            } else {
                throw std::invalid_argument("--" + a + " needs a value");
            }
        }
    }

    std::optional<std::string> get(const std::string& name) const {
        auto it = values_.find(name);
        if (it == values_.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    std::string require(const std::string& name) const {
        auto v = get(name);
        if (!v) {
            throw std::invalid_argument("--" + name + " is required");
        }
        return *v;
    }

    bool flag(const std::string& name) const { return values_.count(name) > 0; }

  private:
    static bool contains(const std::vector<std::string>& v, const std::string& s) {
        for (const auto& x : v) {
            if (x == s) {
                return true;
            }
        }
        return false;
    }

    std::map<std::string, std::string> values_;
};

}  // namespace mm::app
