#pragma once
#include "model.h"
#include <algorithm>
#include <chrono>
#include <utility>

int reportLoop();
bool parseReport(const char* bytes, size_t length, Card& out);

inline bool isReport(const Card& c) { return c.id.compare(0, 7, L"report:") == 0; }

// Only the UI thread mutates the inbox. Reports carry plain text, never a
// target URI or executable action. Repeated updates replace the same session.
class Inbox {
    std::vector<Card> recent;
    static int64_t clockMs() {
        using namespace std::chrono;
        return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    }
public:
    void accept(Card card, int64_t now = clockMs()) {
        card.updatedAt = now;
        auto found = std::find_if(recent.begin(), recent.end(), [&](const Card& c){ return c.id == card.id; });
        if (found != recent.end()) recent.erase(found);
        recent.insert(recent.begin(), std::move(card));
        if (recent.size() > 48) recent.pop_back();
    }
    void merge(Snapshot& snapshot, int64_t now = clockMs()) {
        auto& cards = snapshot.cards;
        cards.erase(std::remove_if(cards.begin(), cards.end(), isReport), cards.end());
        recent.erase(std::remove_if(recent.begin(), recent.end(), [&](const Card& c){
            return now - c.updatedAt >= 86400000;
        }), recent.end());
        for (auto c : recent) {
            if (c.state == L"active" && now - c.updatedAt >= 180000) c.state = L"stale";
            cards.push_back(std::move(c));
        }
    }
};
