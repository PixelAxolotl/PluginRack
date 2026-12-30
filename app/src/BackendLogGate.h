#pragma once

#include <mutex>
#include <set>
#include <string>

namespace pluginrack {

// Deduplicates optional-backend failure messages while the backend is
// unavailable. An available backend reports every message, and a state change
// forgets the old outage.
class BackendLogGate {
public:
    bool shouldLog(const std::string& message) {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (available_) return true;
        return seen_.insert(message).second;
    }

    void setAvailable(bool available) {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (available == available_) return;
        available_ = available;
        seen_.clear();
    }

private:
    std::mutex mutex_;
    bool available_ = false;
    std::set<std::string> seen_;
};

} // namespace pluginrack
