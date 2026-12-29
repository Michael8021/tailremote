#pragma once
#include "AssistBridge.h"
#include "rtc/Session.h"
#include <atomic>
#include <memory>
#include <string>

namespace tv::assist {

// File transfers of one session over its direct connection instead of through the relay. Only the two
// file requests are possible here; the relay decides about everything else.
class Files final : public Rtc::FileLink {
public:
    Files(uint16_t port, std::string token, Bridge::Send send);
    void receive(const uint8_t* data, size_t size) override;
    void stop() override;

private:
    Bridge bridge_;
    std::atomic_bool broken_{false};
};

} // namespace tv::assist
