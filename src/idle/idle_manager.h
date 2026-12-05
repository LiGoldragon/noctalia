#pragma once

#include "config/config_service.h"
#include "core/timer_manager.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

class WaylandConnection;
struct ext_idle_notification_v1;
struct IdleManagerTestAccess;

class IdleManager {
public:
  /// Runs the resolved idle or resume action for this behavior.
  using ActionRunner = std::function<bool(const IdleBehaviorConfig& behavior, const IdleActionRequest& action)>;
  /// Starts the pre-action fade overlay; call `onFadeComplete` once every output has finished fading.
  /// `willLockSession` is true when the idle action locks the session, so the caller can capture
  /// a clean desktop snapshot before the overlay fades in.
  using GraceBeginCallback = std::function<void(
      const std::string& behaviorName, std::chrono::milliseconds fadeDuration, bool willLockSession,
      std::function<void()> onFadeComplete
  )>;
  /// `userCancelled` is true when input resumed during the fade before the idle action ran.
  /// `willLockSession` is true when a pending idle action would lock the session (Lock / LockAndSuspend).
  /// Invoked before idle actions run so the overlay can be torn down before suspend freezes the process.
  using GraceEndCallback = std::function<void(bool userCancelled, bool willLockSession)>;

  IdleManager();
  ~IdleManager();

  IdleManager(const IdleManager&) = delete;
  IdleManager& operator=(const IdleManager&) = delete;

  bool initialize(WaylandConnection& wayland, GraceBeginCallback onBegin, GraceEndCallback onEnd);
  void setActionRunner(ActionRunner runner);
  void setInputLockGraceCallbacks(
      std::function<void(std::chrono::milliseconds, std::function<void()>)> onBegin, std::function<void()> onEnd
  );
  void setLiveIdleChangeCallback(std::function<void()> callback);
  void reload(const IdleConfig& config);
  /// D-Bus screensaver inhibits apply only to ordinary idle behaviors.
  void setScreenSaverInhibitLocks(std::int64_t locks);
  /// While locked, behaviors with a positive lockedTimeoutSeconds re-arm at that shorter timeout.
  void setSessionLocked(bool locked);
  /// Seconds the compositor has reported session-idle (1s heartbeat notification); 0 when active.
  [[nodiscard]] std::int64_t liveIdleSeconds() const noexcept { return m_liveIdleSeconds; }
  void onSecondTick();
  static void handleIdled(void* data, ext_idle_notification_v1* notification);
  static void handleResumed(void* data, ext_idle_notification_v1* notification);
  static void handleHeartbeatIdled(void* data, ext_idle_notification_v1* notification);
  static void handleHeartbeatResumed(void* data, ext_idle_notification_v1* notification);

private:
  friend struct IdleManagerTestAccess;

  using DiagnosticClock = std::chrono::steady_clock;

  enum class BehaviorPhase : std::uint8_t {
    Waiting,
    Fading,
    Idled,
  };

  enum class NotificationRegistrationCause : std::uint8_t {
    InitialConfig,
    ConfigReload,
    SessionState,
    ScreenSaverSuppressedTimeout,
    ScreenSaverReleaseAfterSuppression,
  };

  struct BehaviorState {
    IdleManager* owner = nullptr;
    IdleBehaviorConfig config;
    ext_idle_notification_v1* notification = nullptr;
    bool inputOnlyLock = false;
    BehaviorPhase phase = BehaviorPhase::Waiting;
    std::uint64_t notificationGeneration = 0;
    DiagnosticClock::time_point registeredAt{};
  };

  [[nodiscard]] static std::string_view behaviorPhaseName(BehaviorPhase phase) noexcept;
  [[nodiscard]] static std::string_view notificationRegistrationCauseName(NotificationRegistrationCause cause) noexcept;
  [[nodiscard]] static std::int64_t monotonicMilliseconds(DiagnosticClock::time_point time) noexcept;
  [[nodiscard]] static std::int64_t
  elapsedMilliseconds(DiagnosticClock::time_point start, DiagnosticClock::time_point end) noexcept;
  [[nodiscard]] double effectiveTimeoutSeconds(const IdleBehaviorConfig& config) const;
  void clearBehaviors();
  void syncHeartbeat();
  void destroyHeartbeat();
  void notifyLiveIdleChanged();
  void createBehavior(const IdleBehaviorConfig& config, NotificationRegistrationCause cause);
  void recreateBehaviorNotification(BehaviorState& behavior, NotificationRegistrationCause cause);
  void recreateBehaviorNotifications(NotificationRegistrationCause cause);
  bool runBehavior(BehaviorState& behavior);
  void runResumeBehavior(BehaviorState& behavior);
  bool runAction(const IdleBehaviorConfig& behavior, const IdleActionRequest& action) const;
  void cancelActiveGrace(bool userCancelled);
  void graceFadeComplete();
  void joinActiveGrace(BehaviorState& behavior);
  void beginInputLockGrace(BehaviorState& behavior);
  void cancelInputLockGrace();
  void finishInputLockGrace(std::uint64_t generation);
  [[nodiscard]] bool hasActiveGrace() const noexcept { return !m_graceBehaviors.empty(); }

  WaylandConnection* m_wayland = nullptr;
  ActionRunner m_actionRunner;
  GraceBeginCallback m_onGraceBegin;
  GraceEndCallback m_onGraceEnd;
  std::function<void()> m_onLiveIdleChange;
  IdleConfig m_idleConfig;
  Timer m_graceFallbackTimer;
  std::vector<BehaviorState*> m_graceBehaviors;
  bool m_activeGraceWillLock = false;
  std::uint64_t m_graceGeneration = 0;
  std::function<void(std::chrono::milliseconds, std::function<void()>)> m_onInputLockGraceBegin;
  std::function<void()> m_onInputLockGraceEnd;
  BehaviorState* m_fadingInputLock = nullptr;
  Timer m_inputLockGraceTimer;
  DiagnosticClock::time_point m_inputLockNotBefore{};
  std::uint64_t m_inputLockGraceGeneration = 0;
  std::vector<std::unique_ptr<BehaviorState>> m_behaviors;
  ext_idle_notification_v1* m_heartbeatNotification = nullptr;
  bool m_heartbeatCompositorIdle = false;
  std::int64_t m_liveIdleSeconds = 0;
  std::int64_t m_screenSaverInhibitLocks = 0;
  bool m_idledWhileScreenSaverInhibited = false;
  bool m_sessionLocked = false;
  bool m_hasLoadedIdleConfig = false;
  std::uint64_t m_nextNotificationGeneration = 0;
};
