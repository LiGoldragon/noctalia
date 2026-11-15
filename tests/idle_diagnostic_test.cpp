#include "idle/idle_manager.h"
#include "tests/test_check.h"

#include <chrono>
#include <string_view>

struct IdleManagerTestAccess {
  static std::string_view phaseName(IdleManager::BehaviorPhase phase) { return IdleManager::behaviorPhaseName(phase); }

  static std::string_view registrationCauseName(IdleManager::NotificationRegistrationCause cause) {
    return IdleManager::notificationRegistrationCauseName(cause);
  }

  static std::int64_t elapsed(std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point end) {
    return IdleManager::elapsedMilliseconds(start, end);
  }

  static bool everyMetadataClassIsStable() {
    using Phase = IdleManager::BehaviorPhase;
    using Cause = IdleManager::NotificationRegistrationCause;
    return phaseName(Phase::Waiting) == "waiting"
        && phaseName(Phase::Fading) == "fading"
        && phaseName(Phase::Idled) == "idled"
        && registrationCauseName(Cause::InitialConfig) == "initial-config"
        && registrationCauseName(Cause::ConfigReload) == "config-reload"
        && registrationCauseName(Cause::SessionState) == "session-state"
        && registrationCauseName(Cause::ScreenSaverSuppressedTimeout) == "screensaver-suppressed-timeout"
        && registrationCauseName(Cause::ScreenSaverReleaseAfterSuppression) == "screensaver-release-after-suppression";
  }
};

int main() {
  using namespace std::chrono_literals;

  TEST_CHECK(IdleManagerTestAccess::everyMetadataClassIsStable());

  const auto start = std::chrono::steady_clock::time_point{1000ms};
  TEST_CHECK(IdleManagerTestAccess::elapsed(start, start + 2500ms) == 2500);
  TEST_CHECK(IdleManagerTestAccess::elapsed(start, start) == 0);
  TEST_CHECK(IdleManagerTestAccess::elapsed(start, start - 1ms) == 0);
  return 0;
}
