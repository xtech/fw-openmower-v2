#ifndef SOUND_SERVICE_HPP
#define SOUND_SERVICE_HPP

#include <etl/atomic.h>

#include <SoundServiceBase.hpp>
#include <drivers/sound/sound_state_machine.hpp>

#include "sound_settings.hpp"

using namespace xbot::service;
/** @brief The sound driver (StateMachine, Signals, …) — spelled `sound::` below. */
namespace sound = xbot::driver::sound;

/** @brief The low-level sound service: owns the player and runs the state machine. */
class SoundService : public SoundServiceBase, public sound::SoundOutput {
 public:
  explicit SoundService(uint16_t service_id) : SoundServiceBase(service_id, wa, sizeof(wa)) {
  }

  bool IsHealthy() override {
    return IsRunning() && definitions_configured_;
  }

  /**
   * @brief Latest known master volume (0..100) - the base for the next key step.
   *
   * A request the service has not applied yet wins over the applied value (the service runs
   * on its own 100 ms tick), so quick presses accumulate. The request's value and its
   * "pending" flag share one atomic word, so a pending value can never be read without its
   * flag - and the service retires exactly the request it applied (see ApplyVolumeRequest).
   */
  uint8_t GetVolume() const {
    const uint16_t pending = pending_volume_.load();
    return (pending != 0U) ? static_cast<uint8_t>(pending & 0xFFU) : volume_.load();
  }

  /**
   * @brief Request a new master volume (0..100) from the UI thread.
   *
   * Only records the wish (one atomic word); the service thread applies it in OnLoop():
   * clamp, player, Volume output and the delayed flash write all stay on one thread, so the
   * caller never touches the player or the packet layer. The request also works while
   * the service is not claimed, i.e. without any high level. A high level update that
   * arrives later supersedes a request that is still in flight (last event wins).
   */
  void RequestVolume(uint8_t volume) {
    pending_volume_.store(static_cast<uint16_t>(kPendingFlag | volume));
  }

  /** @brief Play one catalogued sound as UI feedback (the volume keys). */
  void PlayUiSound(SoundId id);

 private:
  etl::atomic<bool> definitions_configured_{false};

  /**
   * @brief Drives the announcements: a state change in, stop/play calls out.
   *
   * The input hooks are static functions of this class; the output is this service as
   * SoundOutput. The machine itself stays free of services and of the player (see
   * drivers/sound/sound_state_machine.hpp).
   */
  sound::StateMachine machine_{*this, {&SoundService::AmbientPolicyFor, &SoundService::Dice}};

  /** @brief every/chance of one sound as configured (the machine's policy hook). */
  static sound::AmbientPolicy AmbientPolicyFor(SoundId id);
  /** @brief true with the given probability (the machine's dice hook). */
  static bool Dice(uint8_t chance_pct);

  /** @brief Snapshot of the state the machine reacts to, read from the other services. */
  sound::Signals ReadSignals();
  /** @brief Log the sound-relevant inputs whenever they change (see the .cpp). */
  void LogSignalChanges(sound::Signals now);

  /** @brief Output: stop the current playback and clear the player queue. */
  void StopPlayback() override;
  /** @brief Output: push one sound into the player queue (order is the play order). */
  void PlaySound(SoundId id) override;

  /** @brief Previous snapshot, so the state trace only prints something that changed. */
  sound::Signals last_signals_ = 0U;

  /**
   * @brief Monotonic millisecond clock for the machine, built from the loop's deltas.
   *
   * getTimeMicros() is a 32-bit microsecond counter (it wraps after ~71 minutes), and the
   * machine compares timestamps up to a minute apart — so the wrapping value is turned
   * into a monotonic one here.
   */
  uint32_t last_loop_micros_ = 0;
  uint32_t now_ms_ = 0;

  /** @brief Advance the sound tick and run one machine update. */
  uint32_t OnLoop(uint32_t now_micros, uint32_t last_tick_micros) override;

  /** @brief Load the stored master volume and apply it to the player (before any sound). */
  void OnCreate() override;

  /** @brief Apply a new high-level definitions blob. */
  bool OnRegisterSoundDefinitionsChanged(const void* data, size_t length) override;
  /**
   * @brief Apply the high level's volume request.
   *
   * 0..100 sets the master volume, a negative value means "keep what the firmware has
   * stored" (services/sound/volume sends -1 by default).
   */
  void OnVolumeChanged(const int8_t& new_value) override;

  /** @brief Apply a volume on the service thread: clamp, player, Volume output, save timer. */
  void SetVolume(uint8_t volume);
  /** @brief Pick up a volume the UI requested through RequestVolume(). */
  void ApplyVolumeRequest();
  /** @brief Write the volume to flash once it has been stable for kVolumeSaveDelayMs. */
  void SaveVolumeWhenSettled();

  /** @brief Master volume the player uses and the Volume output reports (0..100). */
  etl::atomic<uint8_t> volume_{sound::kDefaultMasterVolume};
  /**
   * @brief One atomic word for "the UI wants X": bits 0..7 = volume, bit 8 = request set.
   *
   * A single word instead of a value plus a flag, so a reader can never see the flag without
   * its value and the service can retire exactly the request it applied
   * (compare_exchange in ApplyVolumeRequest).
   */
  etl::atomic<uint16_t> pending_volume_{0U};
  static constexpr uint16_t kPendingFlag = 0x100U;
  /** @brief When volume_ last changed, for the delayed flash write (service thread only). */
  uint32_t volume_change_ms_ = 0;
  bool volume_save_pending_ = false;

  /* RPCs (services/sound_service.json): let a host audition sounds at runtime.
     Return 1 = accepted, 0 = rejected */
  /** @brief RPC: play one configured SoundId. */
  void RPCPlaySound(uint16_t call_id, SoundId Sound) override;
  /** @brief RPC: play a synthesised tone. */
  void RPCPlayTone(uint16_t call_id, uint16_t Freq, uint16_t DurationMs, uint8_t Volume, uint8_t Preempt) override;
  /** @brief RPC: play a synthesised sequence. The notes stay in the received packet. */
  void RPCPlaySequence(uint16_t call_id, const uint8_t* Sequence, uint32_t SequenceLen, Waveform Wave, uint8_t Volume,
                       uint8_t Unison, uint16_t DetuneHz, uint8_t AttackMs, uint8_t DecayMs, uint8_t Preempt,
                       uint16_t RepeatMs) override;
  /** @brief RPC: play an MP3 from the sound store. */
  void RPCPlayMp3(uint16_t call_id, const char* Path, uint32_t PathLen, uint8_t Preempt) override;
  /** @brief RPC: stop playback and clear the queue. */
  void RPCStop(uint16_t call_id) override;

  // Measured high-water mark after a definitions sync and playback: 2988 bytes (thread
  // watermark), so 3584 leaves ~0.9 KB free for the error/LittleFS paths.
  THD_WORKING_AREA(wa, 3584){};
};

#endif  // SOUND_SERVICE_HPP
