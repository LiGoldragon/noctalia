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

  static bool screenSaverVetoRemainsOrdinary() {
    using Phase = IdleManager::BehaviorPhase;
    IdleManager manager;
    manager.m_idleConfig.preActionFadeSeconds = 0;
    int locks = 0;
    int commands = 0;
    manager.setActionRunner([&](const IdleBehaviorConfig&, const IdleActionRequest& action) {
      locks += action.kind == IdleActionKind::Lock;
      commands += action.kind == IdleActionKind::Command;
      return true;
    });
    manager.setScreenSaverInhibitLocks(1);

    IdleManager::BehaviorState ordinary;
    ordinary.owner = &manager;
    ordinary.config.action = "command";
    ordinary.config.command = "screen-off-fixture";
    IdleManager::handleIdled(&ordinary, nullptr);

    IdleManager::BehaviorState inputLock;
    inputLock.owner = &manager;
    inputLock.config.action = "lock_input_only";
    inputLock.inputOnlyLock = true;
    // The callbacks use notification identity only; this is not a Wayland object.
    inputLock.notification = reinterpret_cast<ext_idle_notification_v1*>(&inputLock);
    IdleManager::handleIdled(&inputLock, nullptr); // No action on a stale callback.
    if (locks != 0 || inputLock.phase != Phase::Waiting) {
      return false;
    }
    IdleManager::handleIdled(&inputLock, inputLock.notification);
    if (locks != 1 || commands != 0 || ordinary.phase != Phase::Waiting || inputLock.phase != Phase::Idled) {
      return false;
    }
    IdleManager::handleResumed(&inputLock, inputLock.notification);
    manager.setSessionLocked(true);
    IdleManager::handleIdled(&inputLock, inputLock.notification);
    return locks == 1 && commands == 0 && inputLock.phase == Phase::Waiting;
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
  TEST_CHECK(IdleManagerTestAccess::screenSaverVetoRemainsOrdinary());

  const auto start = std::chrono::steady_clock::time_point{1000ms};
  TEST_CHECK(IdleManagerTestAccess::elapsed(start, start + 2500ms) == 2500);
  TEST_CHECK(IdleManagerTestAccess::elapsed(start, start) == 0);
  TEST_CHECK(IdleManagerTestAccess::elapsed(start, start - 1ms) == 0);
  return 0;
}
