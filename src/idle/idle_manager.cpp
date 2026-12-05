#include "idle/idle_manager.h"

#include "config/config_types.h"
#include "core/deferred_call.h"
#include "core/log.h"
#include "ext-idle-notify-v1-client-protocol.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>
#include <string_view>
#include <utility>

namespace {

  constexpr Logger kLog("idle");

  constexpr std::uint32_t kHeartbeatTimeoutMs = 1000;
  constexpr double kMaxIdleTimeoutMs = static_cast<double>(std::numeric_limits<std::uint32_t>::max());

  const ext_idle_notification_v1_listener kIdleNotificationListener = {
      .idled = &IdleManager::handleIdled,
      .resumed = &IdleManager::handleResumed,
  };

  const ext_idle_notification_v1_listener kHeartbeatListener = {
      .idled = &IdleManager::handleHeartbeatIdled,
      .resumed = &IdleManager::handleHeartbeatResumed,
  };

  std::uint32_t timeoutSecondsToMilliseconds(double timeoutSeconds) {
    const double timeoutMs = std::clamp(std::ceil(timeoutSeconds * 1000.0), 1.0, kMaxIdleTimeoutMs);
    return static_cast<std::uint32_t>(timeoutMs);
  }

} // namespace

IdleManager::IdleManager() = default;

IdleManager::~IdleManager() {
  // The application owns the overlay; its teardown does not call back into the manager.
  m_onInputLockGraceEnd = {};
  clearBehaviors();
  destroyHeartbeat();
}

std::string_view IdleManager::behaviorPhaseName(BehaviorPhase phase) noexcept {
  switch (phase) {
  case BehaviorPhase::Waiting:
    return "waiting";
  case BehaviorPhase::Fading:
    return "fading";
  case BehaviorPhase::Idled:
    return "idled";
  }
  return "unknown";
}

std::string_view IdleManager::notificationRegistrationCauseName(NotificationRegistrationCause cause) noexcept {
  switch (cause) {
  case NotificationRegistrationCause::InitialConfig:
    return "initial-config";
  case NotificationRegistrationCause::ConfigReload:
    return "config-reload";
  case NotificationRegistrationCause::SessionState:
    return "session-state";
  case NotificationRegistrationCause::ScreenSaverSuppressedTimeout:
    return "screensaver-suppressed-timeout";
  case NotificationRegistrationCause::ScreenSaverReleaseAfterSuppression:
    return "screensaver-release-after-suppression";
  }
  return "unknown";
}

std::int64_t IdleManager::monotonicMilliseconds(DiagnosticClock::time_point time) noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count();
}

std::int64_t
IdleManager::elapsedMilliseconds(DiagnosticClock::time_point start, DiagnosticClock::time_point end) noexcept {
  if (end <= start) {
    return 0;
  }
  return std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
}

bool IdleManager::initialize(WaylandConnection& wayland, GraceBeginCallback onBegin, GraceEndCallback onEnd) {
  m_wayland = &wayland;
  m_onGraceBegin = std::move(onBegin);
  m_onGraceEnd = std::move(onEnd);
  if (!m_wayland->hasIdleNotifier()) {
    kLog.info("idle notify protocol unavailable");
  }
  return true;
}

void IdleManager::setActionRunner(ActionRunner runner) { m_actionRunner = std::move(runner); }

void IdleManager::setInputLockGraceCallbacks(
    std::function<void(std::chrono::milliseconds, std::function<void()>)> onBegin, std::function<void()> onEnd
) {
  m_onInputLockGraceBegin = std::move(onBegin);
  m_onInputLockGraceEnd = std::move(onEnd);
}

void IdleManager::setLiveIdleChangeCallback(std::function<void()> callback) {
  m_onLiveIdleChange = std::move(callback);
}

void IdleManager::notifyLiveIdleChanged() {
  if (m_onLiveIdleChange) {
    m_onLiveIdleChange();
  }
}

void IdleManager::setScreenSaverInhibitLocks(std::int64_t locks) {
  const std::int64_t next = std::max<std::int64_t>(0, locks);
  const bool wasInhibited = m_screenSaverInhibitLocks > 0;
  m_screenSaverInhibitLocks = next;
  const bool inhibited = m_screenSaverInhibitLocks > 0;
  if (!wasInhibited && inhibited) {
    kLog.info(
        "idle diagnostic class=screensaver-inhibition-entered locks={} monotonic_ms={}", m_screenSaverInhibitLocks,
        monotonicMilliseconds(DiagnosticClock::now())
    );
    m_heartbeatCompositorIdle = false;
    if (m_liveIdleSeconds != 0) {
      m_liveIdleSeconds = 0;
      notifyLiveIdleChanged();
    }
  }
  if (wasInhibited && !inhibited) {
    kLog.info(
        "idle diagnostic class=screensaver-inhibition-left locks={} monotonic_ms={}", m_screenSaverInhibitLocks,
        monotonicMilliseconds(DiagnosticClock::now())
    );
    if (m_idledWhileScreenSaverInhibited) {
      m_idledWhileScreenSaverInhibited = false;
      recreateBehaviorNotifications(NotificationRegistrationCause::ScreenSaverReleaseAfterSuppression);
    }
  }
}

void IdleManager::setSessionLocked(bool locked) {
  if (m_sessionLocked == locked) {
    return;
  }
  m_sessionLocked = locked;
  recreateBehaviorNotifications(NotificationRegistrationCause::SessionState);
}

double IdleManager::effectiveTimeoutSeconds(const IdleBehaviorConfig& config) const {
  if (m_sessionLocked && std::isfinite(config.lockedTimeoutSeconds) && config.lockedTimeoutSeconds > 0.0) {
    return config.lockedTimeoutSeconds;
  }
  return config.timeoutSeconds;
}

void IdleManager::reload(const IdleConfig& config) {
  const NotificationRegistrationCause registrationCause = m_hasLoadedIdleConfig
      ? NotificationRegistrationCause::ConfigReload
      : NotificationRegistrationCause::InitialConfig;
  m_hasLoadedIdleConfig = true;
  clearBehaviors();
  m_idleConfig = config;

  if (m_wayland == nullptr) {
    destroyHeartbeat();
    return;
  }
  if (!m_wayland->hasIdleNotifier()) {
    kLog.info("idle notify protocol unavailable; idle behaviors not registered");
    destroyHeartbeat();
    return;
  }
  if (m_wayland->seat() == nullptr) {
    kLog.warn("cannot register idle behaviors without a Wayland seat");
    destroyHeartbeat();
    return;
  }

  const auto enabledLockRows = std::ranges::count_if(config.behaviors, [](const IdleBehaviorConfig& behavior) {
    return behavior.enabled && resolveIdleBehaviorActions(behavior).idleAction.kind == IdleActionKind::Lock;
  });
  for (const auto& behavior : config.behaviors) {
    if (behavior.enabled && resolveIdleBehaviorActions(behavior).inputOnlyLock && enabledLockRows != 1) {
      kLog.warn("input-only idle lock refused: expected one enabled native lock row");
      continue;
    }
    createBehavior(behavior, registrationCause);
  }
  syncHeartbeat();
}

void IdleManager::onSecondTick() {
  if (m_heartbeatCompositorIdle && m_screenSaverInhibitLocks == 0) {
    ++m_liveIdleSeconds;
  }
}

void IdleManager::syncHeartbeat() {
  destroyHeartbeat();
  if (m_wayland == nullptr || !m_wayland->hasIdleNotifier() || m_wayland->seat() == nullptr) {
    m_heartbeatCompositorIdle = false;
    m_liveIdleSeconds = 0;
    return;
  }

  m_heartbeatNotification = m_wayland->createIdleNotification(kHeartbeatTimeoutMs);
  if (m_heartbeatNotification == nullptr) {
    kLog.warn("failed to register idle heartbeat for live status");
    return;
  }

  ext_idle_notification_v1_add_listener(m_heartbeatNotification, &kHeartbeatListener, this);
  kLog.debug("registered idle heartbeat ({}ms)", kHeartbeatTimeoutMs);
}

void IdleManager::destroyHeartbeat() {
  if (m_heartbeatNotification != nullptr) {
    ext_idle_notification_v1_destroy(m_heartbeatNotification);
    m_heartbeatNotification = nullptr;
  }
  m_heartbeatCompositorIdle = false;
  m_liveIdleSeconds = 0;
}

void IdleManager::clearBehaviors() {
  cancelActiveGrace(false);
  cancelInputLockGrace();
  for (auto& behavior : m_behaviors) {
    if (behavior->notification != nullptr) {
      ext_idle_notification_v1_destroy(behavior->notification);
      behavior->notification = nullptr;
    }
  }
  m_behaviors.clear();
}

void IdleManager::recreateBehaviorNotification(
    BehaviorState& behavior, NotificationRegistrationCause registrationCause
) {
  if (m_wayland == nullptr || !m_wayland->hasIdleNotifier() || m_wayland->seat() == nullptr) {
    return;
  }

  // Re-arming an idled behavior (e.g. on unlock) has no natural resume event, so run it here —
  // otherwise screen_off's display-off is never undone and the screen stays black.
  if (behavior.phase == BehaviorPhase::Idled) {
    runResumeBehavior(behavior);
  }

  if (behavior.notification != nullptr) {
    ext_idle_notification_v1_destroy(behavior.notification);
    behavior.notification = nullptr;
  }
  behavior.phase = BehaviorPhase::Waiting;
  if (behavior.inputOnlyLock && m_sessionLocked) {
    return; // Arm the full configured wait on the locked -> unlocked transition.
  }

  const double timeout = effectiveTimeoutSeconds(behavior.config);
  if (!behavior.config.enabled || !std::isfinite(timeout) || timeout <= 0.0) {
    return;
  }

  const auto timeoutMs = timeoutSecondsToMilliseconds(timeout);
  behavior.notification = behavior.inputOnlyLock ? m_wayland->createInputIdleNotification(timeoutMs)
                                                 : m_wayland->createIdleNotification(timeoutMs);
  if (behavior.notification == nullptr) {
    kLog.warn("failed to re-register idle behavior '{}'", behavior.config.name);
    return;
  }
  ext_idle_notification_v1_add_listener(behavior.notification, &kIdleNotificationListener, &behavior);
  behavior.notificationGeneration = ++m_nextNotificationGeneration;
  behavior.registeredAt = DiagnosticClock::now();
  kLog.info(
      "idle diagnostic behavior='{}' class=registration cause={} phase={} generation={} timeout_ms={} "
      "monotonic_ms={}",
      behavior.config.name, notificationRegistrationCauseName(registrationCause), behaviorPhaseName(behavior.phase),
      behavior.notificationGeneration, timeoutMs, monotonicMilliseconds(behavior.registeredAt)
  );
}

void IdleManager::recreateBehaviorNotifications(NotificationRegistrationCause registrationCause) {
  if (m_wayland == nullptr || !m_wayland->hasIdleNotifier() || m_wayland->seat() == nullptr) {
    return;
  }

  cancelActiveGrace(false);
  if (registrationCause == NotificationRegistrationCause::SessionState) {
    cancelInputLockGrace();
  }
  for (auto& behavior : m_behaviors) {
    if (!behavior->inputOnlyLock || registrationCause == NotificationRegistrationCause::SessionState) {
      recreateBehaviorNotification(*behavior, registrationCause);
    }
  }
  kLog.debug("idle behavior notifications re-armed");
}

void IdleManager::createBehavior(const IdleBehaviorConfig& config, NotificationRegistrationCause registrationCause) {
  if (!config.enabled) {
    return;
  }
  if (!std::isfinite(config.timeoutSeconds) || config.timeoutSeconds < 0.0) {
    kLog.warn("idle behavior '{}' ignored: timeout must be >= 0 seconds", config.name);
    return;
  }
  if (!std::isfinite(config.lockedTimeoutSeconds) || config.lockedTimeoutSeconds < 0.0) {
    kLog.warn("idle behavior '{}' ignored: locked timeout must be >= 0 seconds", config.name);
    return;
  }
  if (config.timeoutSeconds == 0.0 && config.lockedTimeoutSeconds == 0.0) {
    kLog.debug("idle behavior '{}' disabled by zero timeout", config.name);
    return;
  }
  const ResolvedIdleBehavior resolved = resolveIdleBehaviorActions(config);
  if (resolved.idleAction.kind == IdleActionKind::None) {
    kLog.warn("idle behavior '{}' ignored: needs an action", config.name);
    return;
  }

  auto behavior = std::make_unique<BehaviorState>();
  behavior->owner = this;
  behavior->config = config;
  behavior->inputOnlyLock = resolved.inputOnlyLock;
  recreateBehaviorNotification(*behavior, registrationCause);
  kLog.info(
      "registered idle behavior '{}' timeout={}s locked_timeout={}s", config.name, config.timeoutSeconds,
      config.lockedTimeoutSeconds
  );
  m_behaviors.push_back(std::move(behavior));
}

bool IdleManager::runBehavior(BehaviorState& behavior) {
  const ResolvedIdleBehavior resolved = resolveIdleBehaviorActions(behavior.config);
  const bool ok = runAction(behavior.config, resolved.idleAction);
  if (!ok) {
    kLog.warn("idle behavior '{}' action failed", behavior.config.name);
  }
  return ok;
}

void IdleManager::runResumeBehavior(BehaviorState& behavior) {
  const ResolvedIdleBehavior resolved = resolveIdleBehaviorActions(behavior.config);
  if (resolved.resumeAction.kind != IdleActionKind::None && !runAction(behavior.config, resolved.resumeAction)) {
    kLog.warn("idle behavior '{}' native resume action failed", behavior.config.name);
  }
  if (!resolved.resumeCommand.empty()
      && !runAction(
          behavior.config, IdleActionRequest{.kind = IdleActionKind::Command, .command = resolved.resumeCommand}
      )) {
    kLog.warn("idle behavior '{}' resume command failed", behavior.config.name);
  }
}

bool IdleManager::runAction(const IdleBehaviorConfig& behavior, const IdleActionRequest& action) const {
  if (action.kind == IdleActionKind::None) {
    return true;
  }
  if (!m_actionRunner) {
    return false;
  }
  return m_actionRunner(behavior, action);
}

void IdleManager::cancelActiveGrace(bool userCancelled) {
  if (!hasActiveGrace()) {
    return;
  }
  const bool willLockSession = m_activeGraceWillLock;
  for (auto* behavior : m_graceBehaviors) {
    if (behavior != nullptr) {
      behavior->phase = BehaviorPhase::Waiting;
    }
  }
  m_graceBehaviors.clear();
  m_activeGraceWillLock = false;
  m_graceFallbackTimer.stop();
  ++m_graceGeneration;
  if (m_onGraceEnd) {
    m_onGraceEnd(userCancelled, willLockSession);
  }
}

void IdleManager::graceFadeComplete() {
  if (!hasActiveGrace()) {
    return;
  }
  auto behaviors = std::move(m_graceBehaviors);
  m_graceBehaviors.clear();
  m_graceFallbackTimer.stop();

  // End grace (and tear down the overlay) before idle actions. Suspend can freeze the process
  // before a deferred hide runs, leaving the opaque layer surface stuck after resume.
  bool willDispatchLockAction = false;
  for (auto* behavior : behaviors) {
    if (behavior == nullptr || behavior->phase != BehaviorPhase::Fading) {
      continue;
    }
    const IdleActionKind idleKind = resolveIdleBehaviorActions(behavior->config).idleAction.kind;
    if (idleKind == IdleActionKind::Lock || idleKind == IdleActionKind::LockAndSuspend) {
      willDispatchLockAction = true;
    }
  }
  m_activeGraceWillLock = false;
  if (m_onGraceEnd) {
    m_onGraceEnd(false, willDispatchLockAction);
  }

  for (auto* behavior : behaviors) {
    if (behavior == nullptr || behavior->phase != BehaviorPhase::Fading) {
      continue;
    }
    behavior->phase = BehaviorPhase::Idled;
    kLog.info("idle behavior '{}' triggered after pre-action fade", behavior->config.name);
    (void)runBehavior(*behavior);
  }
}

void IdleManager::joinActiveGrace(BehaviorState& behavior) {
  if (std::ranges::contains(m_graceBehaviors, &behavior)) {
    return;
  }
  const IdleActionKind idleKind = resolveIdleBehaviorActions(behavior.config).idleAction.kind;
  if (idleKind == IdleActionKind::Lock || idleKind == IdleActionKind::LockAndSuspend) {
    m_activeGraceWillLock = true;
  }
  behavior.phase = BehaviorPhase::Fading;
  m_graceBehaviors.push_back(&behavior);
}

void IdleManager::beginInputLockGrace(BehaviorState& behavior) {
  const float fadeSeconds = m_idleConfig.preActionFadeSeconds;
  if (!std::isfinite(fadeSeconds) || fadeSeconds <= 0.0005F) {
    behavior.phase = BehaviorPhase::Idled;
    (void)runBehavior(behavior);
    return;
  }
  if (m_fadingInputLock != nullptr) {
    return;
  }

  const auto fade = std::chrono::milliseconds(
      static_cast<int>(std::lround(std::clamp(static_cast<double>(fadeSeconds) * 1000.0, 1.0, 600000.0)))
  );
  behavior.phase = BehaviorPhase::Fading;
  m_fadingInputLock = &behavior;
  m_inputLockNotBefore = DiagnosticClock::now() + fade;
  const auto generation = ++m_inputLockGraceGeneration;
  m_inputLockGraceTimer.start(fade + std::chrono::milliseconds(250), [this, generation]() {
    finishInputLockGrace(generation);
  });
  if (m_onInputLockGraceBegin) {
    m_onInputLockGraceBegin(fade, [this, generation]() {
      DeferredCall::callLater([this, generation]() { finishInputLockGrace(generation); });
    });
  }
}

void IdleManager::cancelInputLockGrace() {
  auto* behavior = std::exchange(m_fadingInputLock, nullptr);
  if (behavior == nullptr) {
    return;
  }
  ++m_inputLockGraceGeneration;
  m_inputLockGraceTimer.stop();
  behavior->phase = BehaviorPhase::Waiting;
  if (m_onInputLockGraceEnd) {
    m_onInputLockGraceEnd();
  }
}

void IdleManager::finishInputLockGrace(std::uint64_t generation) {
  if (m_fadingInputLock == nullptr || generation != m_inputLockGraceGeneration || m_sessionLocked ||
      DiagnosticClock::now() < m_inputLockNotBefore) {
    return;
  }
  auto* behavior = m_fadingInputLock;
  cancelInputLockGrace();
  behavior->phase = BehaviorPhase::Idled;
  (void)runBehavior(*behavior);
}

void IdleManager::handleIdled(void* data, ext_idle_notification_v1* notification) {
  auto* behavior = static_cast<BehaviorState*>(data);
  if (behavior == nullptr || behavior->owner == nullptr) {
    return;
  }
  if (behavior->phase != BehaviorPhase::Waiting) {
    return;
  }

  IdleManager& self = *behavior->owner;
  const auto now = DiagnosticClock::now();
  kLog.info(
      "idle diagnostic behavior='{}' class=protocol-idled phase={} generation={} elapsed_ms={} monotonic_ms={}",
      behavior->config.name, behaviorPhaseName(behavior->phase), behavior->notificationGeneration,
      elapsedMilliseconds(behavior->registeredAt, now), monotonicMilliseconds(now)
  );
  if (behavior->inputOnlyLock) {
    if (!self.m_sessionLocked && notification != nullptr && behavior->notification == notification) {
      self.beginInputLockGrace(*behavior);
    }
    return;
  }
  if (self.m_screenSaverInhibitLocks > 0) {
    self.m_idledWhileScreenSaverInhibited = true;
    kLog.info(
        "idle behavior '{}' suppressed (screensaver inhibit locks={})", behavior->config.name,
        self.m_screenSaverInhibitLocks
    );
    self.recreateBehaviorNotification(*behavior, NotificationRegistrationCause::ScreenSaverSuppressedTimeout);
    return;
  }

  const float fadeSec = self.m_idleConfig.preActionFadeSeconds;
  if (fadeSec > 0.0005F) {
    assert(self.m_onGraceBegin);
    if (self.hasActiveGrace()) {
      self.joinActiveGrace(*behavior);
      kLog.info("idle behavior '{}' joined active pre-action fade", behavior->config.name);
      return;
    }

    const int fadeMs = static_cast<int>(std::lround(static_cast<double>(fadeSec) * 1000.0));
    const auto fade = std::chrono::milliseconds(std::clamp(fadeMs, 1, 600000));
    kLog.info("idle behavior '{}' pre-action fade {}ms", behavior->config.name, fade.count());
    const IdleActionKind idleKind = resolveIdleBehaviorActions(behavior->config).idleAction.kind;
    const bool willLockSession = idleKind == IdleActionKind::Lock || idleKind == IdleActionKind::LockAndSuspend;
    self.joinActiveGrace(*behavior);
    const std::uint64_t generation = ++self.m_graceGeneration;
    self.m_graceFallbackTimer.start(fade + std::chrono::milliseconds(250), [&self, generation]() {
      if (self.m_graceGeneration != generation || !self.hasActiveGrace()) {
        return;
      }
      kLog.debug("idle pre-action fade fallback completed");
      self.graceFadeComplete();
    });
    self.m_onGraceBegin(behavior->config.name, fade, willLockSession, [ptr = &self, generation]() {
      DeferredCall::callLater([ptr, generation]() {
        if (ptr->m_graceGeneration != generation || !ptr->hasActiveGrace()) {
          return;
        }
        ptr->graceFadeComplete();
      });
    });
    return;
  }

  behavior->phase = BehaviorPhase::Idled;
  kLog.info("idle behavior '{}' triggered", behavior->config.name);
  self.runBehavior(*behavior);
}

void IdleManager::handleResumed(void* data, ext_idle_notification_v1* notification) {
  auto* behavior = static_cast<BehaviorState*>(data);
  if (behavior == nullptr || behavior->owner == nullptr) {
    return;
  }

  IdleManager& self = *behavior->owner;
  const auto now = DiagnosticClock::now();
  kLog.info(
      "idle diagnostic behavior='{}' class=protocol-resumed phase={} generation={} elapsed_ms={} monotonic_ms={}",
      behavior->config.name, behaviorPhaseName(behavior->phase), behavior->notificationGeneration,
      elapsedMilliseconds(behavior->registeredAt, now), monotonicMilliseconds(now)
  );
  if (behavior->inputOnlyLock) {
    if (notification != nullptr && behavior->notification == notification) {
      if (self.m_fadingInputLock == behavior) {
        self.cancelInputLockGrace();
      } else if (behavior->phase == BehaviorPhase::Idled) {
        behavior->phase = BehaviorPhase::Waiting;
      }
    }
    return;
  }
  if (behavior->phase == BehaviorPhase::Fading) {
    kLog.info("idle behavior '{}' pre-action fade cancelled (user active)", behavior->config.name);
    self.cancelActiveGrace(true);
    return;
  }

  if (behavior->phase != BehaviorPhase::Idled) {
    return;
  }

  behavior->phase = BehaviorPhase::Waiting;
  kLog.info("idle behavior '{}' resumed", behavior->config.name);
  self.runResumeBehavior(*behavior);
}

void IdleManager::handleHeartbeatIdled(void* data, ext_idle_notification_v1* /*notification*/) {
  auto* self = static_cast<IdleManager*>(data);
  if (self == nullptr) {
    return;
  }
  if (self->m_screenSaverInhibitLocks > 0) {
    return;
  }
  self->m_heartbeatCompositorIdle = true;
  self->m_liveIdleSeconds = 1;
  self->notifyLiveIdleChanged();
}

void IdleManager::handleHeartbeatResumed(void* data, ext_idle_notification_v1* /*notification*/) {
  auto* self = static_cast<IdleManager*>(data);
  if (self == nullptr) {
    return;
  }
  self->m_heartbeatCompositorIdle = false;
  self->m_liveIdleSeconds = 0;
  self->notifyLiveIdleChanged();
}
