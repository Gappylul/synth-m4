#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

enum class Waveform : uint8_t {
    Square   = 0,
    Triangle = 1,
    Saw      = 2
};

enum class SynthCmdType : uint8_t {
    NoteOn,
    SetVib,
    SetFilt,
    SetWave,
    AllNotesOff
};

struct SynthCmd {
    SynthCmdType type;
    uint32_t value;
};

class SynthEngine {
public:
    static constexpr std::size_t kNumVoices = 3U;

    // Equal-tempered phase increments for Octave 4 (C4..B4) at 20 kHz sample rate:
    // phase_inc = round(freq_hz * 2^32 / 20000)
    static constexpr std::array<uint32_t, 12> kOctave4PhaseInc = {
        56183662U,  // C4  (261.63 Hz)
        59524517U,  // C#4 (277.18 Hz)
        63064028U,  // D4  (293.66 Hz)
        66814010U,  // D#4 (311.13 Hz)
        70786979U,  // E4  (329.63 Hz)
        74996191U,  // F4  (349.23 Hz)
        79455698U,  // F#4 (369.99 Hz)
        84180379U,  // G4  (392.00 Hz)
        89185999U,  // G#4 (415.30 Hz)
        94489281U,  // A4  (440.00 Hz)
        100107907U, // A#4 (466.16 Hz)
        106060631U  // B4  (493.88 Hz)
    };

    static constexpr uint32_t note_phase_inc(uint8_t semitone, uint8_t octave) noexcept {
        const uint32_t base = kOctave4PhaseInc[semitone % 12U];
        if (octave >= 4U) {
            return base << (octave - 4U);
        }
        return base >> (4U - octave);
    }

    void apply_cmd(const SynthCmd& cmd) noexcept {
        switch (cmd.type) {
            case SynthCmdType::NoteOn:
                trigger_note(cmd.value);
                break;
            case SynthCmdType::SetVib:
                vib_depth_ = static_cast<uint8_t>(std::min<uint32_t>(cmd.value, 100U));
                break;
            case SynthCmdType::SetFilt:
                filt_alpha_ = static_cast<uint8_t>(std::clamp<uint32_t>(cmd.value, 1U, 255U));
                break;
            case SynthCmdType::SetWave:
                waveform_ = static_cast<Waveform>(cmd.value % 3U);
                break;
            case SynthCmdType::AllNotesOff:
                for (auto& v : voices_) {
                    v.active = false;
                    v.env = 0U;
                }
                break;
        }
    }

    // Called at 20 kHz inside TIM3_IRQHandler (strictly integer arithmetic)
    uint8_t render_sample() noexcept {
        // 1 kHz envelope tick (every 20 samples)
        if (++env_div_ >= 20U) {
            env_div_ = 0U;
            for (auto& v : voices_) {
                if (!v.active) {
                    continue;
                }
                if (v.hold_ms > 0U) {
                    --v.hold_ms;
                    continue;
                }
                const uint16_t drop = static_cast<uint16_t>((v.env >> 8) + 28U);
                if (v.env <= drop) {
                    v.env = 0U;
                    v.active = false;
                } else {
                    v.env = static_cast<uint16_t>(v.env - drop);
                }
            }
        }

        // ~6 Hz triangle LFO for pitch vibrato
        lfo_phase_ += 1288490U;
        const int32_t lfo_tri = triangle_sample(lfo_phase_); // [-128, +127]

        int32_t mix = 0;
        for (auto& v : voices_) {
            if (!v.active) {
                continue;
            }

            uint32_t inc = v.base_inc;
            if (vib_depth_ > 0U) {
                const int64_t mod = (static_cast<int64_t>(inc) * lfo_tri * vib_depth_) >> 17;
                inc = static_cast<uint32_t>(static_cast<int64_t>(inc) + mod);
            }
            v.phase += inc;

            const int32_t raw_osc = osc_sample(v.phase, waveform_); // [-128, +127]
            const int32_t env_gain = static_cast<int32_t>(v.env >> 7); // [0, 255]
            mix += (raw_osc * env_gain) >> 8; // Full-scale 6.6 Vpp swing on single notes
        }

        // Single-pole Q8 IIR low-pass filter: y[n] += alpha * (x[n] - y[n]) / 256
        const int32_t target_q8 = mix << 8;
        lp_state_q8_ += ((target_q8 - lp_state_q8_) * static_cast<int32_t>(filt_alpha_)) >> 8;
        const int32_t filtered = std::clamp<int32_t>(lp_state_q8_ >> 8, -127, 127);

        return static_cast<uint8_t>(filtered + 128);
    }

private:
    struct Voice {
        uint32_t phase{0U};
        uint32_t base_inc{0U};
        uint16_t env{0U};
        uint16_t hold_ms{0U};
        bool active{false};
    };

    void trigger_note(uint32_t phase_inc) noexcept {
        // Pick an inactive voice, or steal the quietest active voice
        std::size_t chosen = 0U;
        uint16_t lowest_env = 0xFFFFU;
        for (std::size_t i = 0U; i < kNumVoices; ++i) {
            if (!voices_[i].active) {
                chosen = i;
                break;
            }
            if (voices_[i].env < lowest_env) {
                lowest_env = voices_[i].env;
                chosen = i;
            }
        }

        voices_[chosen].phase    = 0U;
        voices_[chosen].base_inc = phase_inc;
        voices_[chosen].env      = 32767U;
        voices_[chosen].hold_ms  = 120U;
        voices_[chosen].active   = true;
    }

    static inline int32_t triangle_sample(uint32_t phase) noexcept {
        const uint32_t p = phase >> 23; // 0..511
        return (p < 256U) ? (static_cast<int32_t>(p) - 128)
                          : (383 - static_cast<int32_t>(p));
    }

    static inline int32_t osc_sample(uint32_t phase, Waveform wave) noexcept {
        switch (wave) {
            case Waveform::Square:
                return ((phase & 0x80000000U) != 0U) ? 127 : -127;
            case Waveform::Triangle:
                return triangle_sample(phase);
            case Waveform::Saw:
                return static_cast<int8_t>(phase >> 24);
        }
        return 0;
    }

    std::array<Voice, kNumVoices> voices_{};
    Waveform waveform_{Waveform::Square};
    uint8_t vib_depth_{15U};
    uint8_t filt_alpha_{255U};
    uint8_t env_div_{0U};
    uint32_t lfo_phase_{0U};
    int32_t lp_state_q8_{0};
};