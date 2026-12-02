#pragma once

#include <string>

#include "activities/Activity.h"
#include "network/FirmwareFlasher.h"
#include "util/TransferLightPulse.h"

/**
 * SD-card based firmware update activity.
 *
 * Flow:
 *  1) onEnter -> push FileBrowserActivity in PickFirmware mode (only .bin files visible).
 *  2) On result: validate the .bin (header magic, size fits OTA partition).
 *  3) Push ConfirmationActivity ("Update firmware?").
 *  4) On confirm: stream the file into the OTA partition via the Arduino Update API,
 *     drawing a progress bar; on success ESP.restart().
 *
 * Used both from Settings -> System -> "SD Card Firmware Update", and as the only
 * activity launched in boot recovery mode (left side button + power on X3).
 */
class SdFirmwareUpdateActivity : public Activity {
 public:
  enum class State {
    PICKING,
    VALIDATING,
    CONFIRMING,
    UPDATING,
    SUCCESS,
    FAILED,
  };

  // A non-empty preselectedPath skips the picker and goes straight to validation
  // and the confirmation prompt (used after a File Transfer exit with flash=).
  explicit SdFirmwareUpdateActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, bool recoveryMode = false,
                                    std::string preselectedPath = {})
      : Activity("SdFirmwareUpdate", renderer, mappedInput),
        recoveryMode(recoveryMode),
        preselectedPath(std::move(preselectedPath)) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return state == State::UPDATING || state == State::VALIDATING; }
  bool skipLoopDelay() override { return state == State::UPDATING; }

 private:
  State state = State::PICKING;
  bool recoveryMode = false;
  std::string preselectedPath;

  std::string firmwarePath;
  size_t firmwareSize = 0;
  size_t writtenBytes = 0;
  // Frontlight warble while flashing, held on at completion (see performUpdate).
  TransferLightPulse flashLight;
  unsigned int lastRenderedPercent = 101;
  std::string errorMessage;
  std::string errorHint;  // second failure line (e.g. the running firmware was kept)
  firmware_flash::Result errorResult = firmware_flash::Result::OK;  // shown as its stable name

  void launchPicker();
  void onPickerResult(const ActivityResult& result);
  void selectFirmware(std::string path);
  bool validateFirmware();
  void setError(firmware_flash::Result result);
  void promptConfirmation();
  void onConfirmationResult(const ActivityResult& result);
  void performUpdate();
};
