#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace trading::binance {

using Parameters = std::vector<std::pair<std::string, std::string>>;

struct HttpResponse {
  unsigned status;
  std::string body;
  std::chrono::seconds retry_after{0};
};

// Injectable boundary: adapters own protocols; this port owns HTTPS/WSS only.
class Transport {
 public:
  virtual ~Transport() = default;
  virtual HttpResponse request(const std::string& method, const std::string& url,
                               const std::string& api_key,
                               std::chrono::milliseconds timeout) = 0;
  virtual void stream(const std::string& url, const std::string& initial_message,
                      const std::atomic<bool>& running,
                      const std::function<void()>& opened,
                      const std::function<void(const std::string&)>& received,
                      std::chrono::milliseconds timeout) = 0;
};

std::shared_ptr<Transport> makeTlsTransport();
std::string encodeQuery(const Parameters& parameters);
std::string hmacSha256(const std::string& secret, const std::string& payload);
std::uint64_t nowNs();

}  // namespace trading::binance
