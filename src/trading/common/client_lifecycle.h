#pragma once

namespace trading {

// requestStop must wake workers without waiting for them. stop joins client-owned
// workers; Node also joins its shared executor after stopping all clients.
// Defaults also support synchronous execution clients with no background I/O.
class ClientLifecycle {
 public:
  virtual ~ClientLifecycle() = default;
  virtual void start() {}
  virtual void requestStop() {}
  virtual void stop() {}
};

}  // namespace trading
