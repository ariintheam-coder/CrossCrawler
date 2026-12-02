#pragma once

#include <Knobs.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "GfxRenderer.h"
#include "MappedInputManager.h"
#include "util/QuickLockTrigger.h"
#include "util/ScreenshotInfo.h"

#ifndef portMUX_INITIALIZER_UNLOCKED
struct portMUX_TYPE {};
#define portMUX_INITIALIZER_UNLOCKED \
  {                                  \
  }
#endif

enum class StrId : uint16_t;
class Activity;    // forward declaration
class RenderLock;  // forward declaration

#if CROSSDINK_APP_CAP_TOUCH
struct LiveLightSwipeState {
  Activity* owner = nullptr;
  bool tracking = false;
  bool active = false;
  bool blocked = false;
  bool changed = false;
  bool initialOn = false;
  uint8_t action = 0;
  int startX = 0;
  int startY = 0;
  int firstX = 0;
  int firstY = 0;
  int secondX = 0;
  int secondY = 0;
  int direction = 0;
  int movementSign = 0;
  bool vertical = false;
  uint8_t initialValue = 0;
};
#endif

enum class RequestUpdateResult { Rendered, Rejected };
enum class HomeMenuItem { NONE, FILE_BROWSER, LIBRARY, FILE_TRANSFER, SETTINGS_MENU, PLUGINS };

/**
 * ActivityManager
 *
 * This mirrors the same concept of Activity in Android, where an activity represents a single screen of the UI. The
 * manager is responsible for launching activities, and ensuring that only one activity is active at a time.
 *
 * It also provides a stack mechanism to allow activities to launch sub-activities and get back the results when the
 * sub-activity is done. For example, the WebServer activity can launch a WifiSelect activity to let the user choose a
 * wifi network, and get back the selected network when the user is done.
 *
 * Main differences from Android's ActivityManager:
 * - No onPause/onResume, since we don't have a concept of background activities
 * - onActivityResult is implemented via a callback instead of a separate method, for simplicity
 */
class ActivityManager {
  friend class RenderLock;

 protected:
  GfxRenderer& renderer;
  MappedInputManager& mappedInput;
  std::vector<std::unique_ptr<Activity>> stackActivities;
  std::unique_ptr<Activity> currentActivity;
#if CROSSDINK_APP_CAP_TOUCH
  LiveLightSwipeState edgeLightSwipe;
  LiveLightSwipeState twoFingerLightSwipe;
#endif

  void exitActivity(const RenderLock& lock);

  // Pending activity to be launched on next loop iteration
  std::unique_ptr<Activity> pendingActivity;
  enum class PendingAction { None, Push, Pop, Replace };
  PendingAction pendingAction = PendingAction::None;
  // Set when an overlay is closed specifically to hand control back to the
  // reader's menu. It must wait until the reader is current again.
  int16_t pendingReaderMenuAction = -1;
  // Target reader retained underneath nested screens while Home/Reader cancels
  // each child through the ordinary activity-result path.
  Activity* pendingHomeReaderTarget = nullptr;
  // Launched by replaceAfterReturn() after the requesting activity has popped.
  std::unique_ptr<Activity> afterReturnActivity;
  // Compared only while the owner is still alive; once it is destroyed the
  // flag below decides, so a reused address can never stand in for it.
  const Activity* afterReturnOwner = nullptr;
  bool afterReturnOwnerExited = false;

  // A one-shot Home selection to restore after Settings replaces Home. This
  // is intentionally not persisted as recent-book order.
  std::string preferredHomeBookPath;
  bool returningHomeThroughSettings = false;
  // True while goToSleep() exits the old activities under an already drawn sleep screen.
  bool sleepScreenShown = false;

  // Task to render and display the activity
  TaskHandle_t renderTaskHandle = nullptr;
  // The task running the current activity's onEnter(), else null. Until it
  // returns, renders wait unless onEnter asked for this one (requestUpdateAndWait,
  // or requestUpdate(true) for a loading screen it keeps working under): stale
  // or background requests must not draw half-set-up state.
  std::atomic<TaskHandle_t> enteringTask{nullptr};
  std::atomic<bool> entryRenderRequested{false};
  void enterCurrentActivity();
  static void renderTaskTrampoline(void* param);
  [[noreturn]] virtual void renderTaskLoop();
  // Whether a FAST refresh in this activity's render may return before the waveform ends.
  static bool allowsDeferredRefresh(const Activity& activity);
  // Ghost Busters (Display setting): a new screen gets this many plain Fast
  // refreshes of its own frame once input and frames pause for the knob below.
  // Only screens whose frame stays in the framebuffer as B/W (menus and reader
  // menus: not the open book, Sleep, Boot or image viewer), not the keyboard
  // (its own typing LUT) and not screens that switch the booster off when idle
  // (transfers, Goodies). The open book gets them only for its first page
  // after opening, shown B/W (Activity::ghostBustersRequested).
  static bool ghostBustersFit(const Activity& activity);
  static KNOB_ALIAS(GHOST_BUSTER_QUIET_MS, ghostBusterQuietMs);  // Goodies > Knobs
  // millis() of the last user input, for Ghost Busters. Main task writes.
  std::atomic<uint32_t> lastInputMs{0};
  static constexpr uint32_t DEFERRED_REFRESH_POLL_MS = 5;
  // Screens that opt in (powerOffPanelWhenIdle) switch the booster off as
  // soon as their frame's refresh is done and no new frame is queued within
  // this poll. Transfer screens rarely redraw (only the signal icon), so each
  // redraw paying the ~127 ms power-on costs less than an idle booster.
  static constexpr uint32_t PANEL_OFF_POLL_MS = DEFERRED_REFRESH_POLL_MS;
  // Input on an opted-in screen powers the booster on early (wakePanelEarly);
  // if no frame follows, it switches off again after this long.
  static KNOB_ALIAS(PANEL_IDLE_OFF_MS, panelIdleOffMs);  // Goodies > Knobs
  // Every other screen keeps the booster on between frames so input never
  // waits on PON, but not through a long dwell: an image held this long under
  // the powered booster ghosts under the next clean refresh (auto-sleep's
  // sleep image). Input powers it back on early, as above.
  static KNOB_ALIAS(PANEL_DWELL_OFF_MS, panelDwellOffMs);  // Goodies > Knobs
  // Render-task notification bit for wakePanelEarly(); renders use eIncrement,
  // so a value of exactly this bit means "wake only, nothing to draw".
  static constexpr uint32_t PANEL_WAKE_BIT = 1UL << 31;
  // Render-task notification bit for dozePanel(): booster off, nothing to draw.
  static constexpr uint32_t PANEL_DOZE_BIT = 1UL << 30;
  // True while the booster is off (boot, idle booster-off); the first input or
  // a boot wake (wakePanelEarly) powers it on.
  std::atomic<bool> panelBoosterOff{true};
  // Set by dozePanel(), cleared by wakePanelEarly(): every screen powers the
  // booster off after its draws, as opted-in screens always do.
  std::atomic<bool> panelDozing{false};

  // Set by requestUpdateAndWait(); read and cleared by the render task after render completes.
  // Note: only one waiting task is supported at a time
  TaskHandle_t waitingTaskHandle = nullptr;
  portMUX_TYPE renderStateMux = portMUX_INITIALIZER_UNLOCKED;

  // Mutex to protect rendering operations from race conditions
  // Must only be used via RenderLock
  SemaphoreHandle_t renderingMutex = nullptr;

  // Whether to trigger a render after the current loop()
  // This variable must only be set by the main loop, to avoid race conditions
  std::atomic<bool> requestedUpdate{false};
  std::atomic<bool> firstFrameRendered{false};
  // A popped full-screen child leaves its pixels in the framebuffer until the
  // restored activity renders. Partial-screen overlays must not preserve that
  // stale child as their backdrop.
  std::atomic<bool> restoredActivityNeedsRender{false};
  // Render task only: the activity the last frame came from (ListSelection).
  const Activity* listSelectionOwner = nullptr;

  Activity* findEpubReader() const;
  bool handleHomeReaderShortcut();
  bool continueHomeReaderUnwind();
  bool handleGlobalHomeGesture();

 public:
  explicit ActivityManager(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : renderer(renderer), mappedInput(mappedInput), renderingMutex(xSemaphoreCreateMutex()) {
    assert(renderingMutex != nullptr && "Failed to create rendering mutex");
    stackActivities.reserve(10);
  }
  ~ActivityManager() { assert(false); /* should never be called */ };

  void begin(uint32_t renderTaskStackBytes = 16384);
  void loop();
  // User input (finger down, button press) or a boot wake: power the panel
  // booster on ahead of the refresh if it is off. Any task.
  void wakePanelEarly();
  // Light Timeout: power the panel booster off on any screen until the next
  // input (wakePanelEarly). Idempotent. Any task.
  void dozePanel();

  // Will replace currentActivity and drop all activities on stack
  void replaceActivity(std::unique_ptr<Activity>&& newActivity);
  // Replace the whole stack with `activity` once the current activity has
  // finished and its parent's result handler has run. Lets a nested screen
  // start a full-stack flow without skipping the parent's own cleanup.
  void replaceAfterReturn(std::unique_ptr<Activity>&& activity);

  // goTo... functions are convenient wrapper for replaceActivity()
  void goToFileTransfer(std::string returnBookPath = {});
  void goToCalibreWireless(const std::string& returnBookPath = {});
  void goToJoinNetworkFileTransfer(const std::string& returnBookPath = {});
  void goToHotspotFileTransfer(const std::string& returnBookPath = {});
  void goToUsbDrive();
  bool resumeFileTransferFromNetworkBoot(uint32_t payload);
  void goToNearbyStatsSync();
  bool goToNearbyBookSend(std::string path, bool returnToReader);
  void goToNearbyBookReceive();
  void goToSettings(bool dismissOnUpSwipe = false);
  void goToFileBrowser(std::string path = {});
  // False when the Library could not be allocated and nothing changed.
  bool goToLibrary();
  void goToBrowser(bool networkBootReady = false);
  bool goToOpdsServer(uint32_t serverIndex, bool networkBootReady = false, bool fromServerList = false);
  void goToPlugins();
  void goToReader(std::string path, bool suppressBackRelease = false, bool allowFastInitialRefresh = false,
                  bool cleanImageBaseOnEntry = false, bool keepWakeFrame = false);
  void goToReaderAndRunMenuAction(std::string path, uint8_t action);
  void preparePluginSleep();
  void goToSleep(bool fromTimeout = false);
  // Runs every activity's onExit (reader progress, reading stats, Home %) before a restart.
  void exitAllActivities();
  void goToBoot();
  void goToFullScreenMessage(StrId title, StrId message);
  void goToCrashReport();
  void goHome(HomeMenuItem initialMenuItem = HomeMenuItem::NONE,
              HalDisplay::RefreshMode initialRefreshMode = HalDisplay::FAST_REFRESH);

  // This will move current activity to stack instead of deleting it
  void pushActivity(std::unique_ptr<Activity>&& activity);

  // Remove the currentActivity, returning the last one on stack
  // Note: if popActivity() on last activity on the stack, we will goHome()
  void popActivity();

  bool preventAutoSleep() const;
  uint32_t msUntilTimedWork() const;
  bool requiresExclusiveStorageLoop() const;
  // The active activity has an open modal that owns all global shortcuts and
  // gestures until it is dismissed.
  bool blocksGlobalInput() const;
  bool isHomeActivity() const;
  // Foreground activity name ("" when none). Main task only.
  const char* currentActivityName() const;
  // No render is queued, running or waiting on the panel. Main task only.
  bool isRenderIdle() const;
  // A frame has been rendered since boot (its refresh may still be running). Any task.
  bool hasRenderedFirstFrame() const { return firstFrameRendered.load(std::memory_order_acquire); }
  // Serial remote control: forwards typed text to the foreground activity.
  bool injectText(const char* utf8);
  bool isReaderActivity() const;
  bool openReaderSettingsForTouchscreenEscapeHatch();
  bool handleHomeButtonBackOrHome();
  bool openReaderMenuFromShortcut();
  bool handleShortcutAction(uint8_t action);
  bool hasActivityNamed(const char* activityName) const;
  // During a pop back to a book list: saves that list's return route to
  // APP_STATE so a silent restart reopens it instead of Home.
  bool saveBookListReturn();
  // Any activity on the stack (or pending) owns the radio. Main task only.
  bool anyActivityUsesWifi() const;
  // Every Wi-Fi activity on the stack shares its link with the remote. Main task only.
  bool wifiActivitiesShareRemote() const;
#ifdef SIMULATOR
  bool isCurrentActivityNamed(const char* activityName) const;
  Activity* simulatorCurrentActivity() const { return currentActivity.get(); }
#endif
  bool isCurrentActivity(const Activity* activity) const { return currentActivity.get() == activity; }
  // onExit() must not draw: the sleep screen is already on the panel.
  bool isSleepScreenShown() const { return sleepScreenShown; }
  bool canSnapshotForSleepOverlay() const;
  bool requestManualReaderRefresh();
  bool handleShortcutAction(CrossPointSettings::SHORT_PWRBTN action);
  bool handleQuickLockUnlock(QuickLockTrigger trigger);
  void persistGlobalSettings();
  bool beginGlobalSettingsEdit();
  void endGlobalSettingsEdit();
  void notifyInputLockChanged(bool locked);
  // Lets the current activity drop optional render work before an event takes
  // the render lock. Main loop only.
  void cancelOptionalRenderWork(const char* reason);
  void notifyUserInput();
  bool skipLoopDelay() const;
  bool allowsRadioIdleSleep() const;
  uint8_t inputPollDelayMs() const;
  std::string getCurrentBookPath() const;
  // Saves the open EPUB reader's position and returns its book, else empty.
  std::string flushEpubProgressForSync();
  // Main loop, render lock held: the current screen redraws its KOSync badge for the next refresh.
  // True when the badge changed.
  bool repaintSyncBadge();
  // Every open reader (current or below it) writes its unsaved position; true when one was pending.
  bool flushHeldProgress();
  ScreenshotInfo getScreenshotInfo() const;

  // If immediate is true, the update will be triggered immediately.
  // Otherwise, it will be deferred until the end of the current loop iteration.
  void requestUpdate(bool immediate = false);
  // The light changed from outside the current screen (remote SET).
  void notifyExternalFrontlightChange();

  // Main-loop only, without RenderLock: restore the reader pixels covered by
  // a dismissed popup inside a partial-screen overlay.
  bool restoreBackdropBehindCurrentOverlay();

  // Trigger a render and block until it completes.
  // Returns Rejected when a synchronous render would be unsafe, such as from the render task,
  // while another task is already waiting, or while holding a RenderLock.
  RequestUpdateResult requestUpdateAndWait();
};

extern ActivityManager activityManager;  // singleton, to be defined in main.cpp
