#include "audio_pwm.hpp"
#include "dwt_profiler.hpp"
#include "spsc_ring_buffer.hpp"
#include "stm32f401xe.h"
#include "synth_engine.hpp"
#include "uart.hpp"
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>

namespace {

enum class Mode : uint8_t {
    Normal,
    Play
};

SpscRingBuffer<SynthCmd, 16> g_cmd_queue;
SynthEngine g_synth;
std::atomic<uint32_t> g_ms_ticks{0U};

struct SeqNote {
    uint8_t semitone; // 0..11, or 255 for rest
    uint8_t octave;
    uint16_t duration_ms;
};

// Opening phrase of Korobeiniki (Tetris Theme A)
constexpr SeqNote kDemoTrack[] = {
    {4, 5, 360}, {11, 4, 180}, {0, 5, 180}, {2, 5, 360}, {0, 5, 180}, {11, 4, 180},
    {9, 4, 360}, {9, 4, 180},  {0, 5, 180}, {4, 5, 360}, {2, 5, 180}, {0, 5, 180},
    {11, 4, 540},              {0, 5, 180}, {2, 5, 360}, {4, 5, 360},
    {0, 5, 360}, {9, 4, 360},  {9, 4, 540}, {255, 4, 180},
    {2, 5, 360}, {5, 5, 180},  {9, 5, 360}, {7, 5, 180}, {5, 5, 180},
    {4, 5, 540},               {0, 5, 180}, {4, 5, 360}, {2, 5, 180}, {0, 5, 180},
    {11, 4, 360},{11, 4, 180}, {0, 5, 180}, {2, 5, 360}, {4, 5, 360},
    {0, 5, 360}, {9, 4, 360},  {9, 4, 540}, {255, 4, 360}
};

void delay_ms(uint32_t ms) noexcept {
    const uint32_t start = g_ms_ticks.load(std::memory_order_relaxed);
    while ((g_ms_ticks.load(std::memory_order_relaxed) - start) < ms) {
        __NOP();
    }
}

void print_prompt(Mode mode, uint8_t octave) noexcept {
    if (mode == Mode::Normal) {
        Uart2::write_str("\r\n[NORMAL] > ");
    } else {
        Uart2::write_str("\r\n[PLAY oct=");
        Uart2::write_int(octave);
        Uart2::write_str("] keys: a w s e d f t g y h u j k | z/x: oct | 1/2/3: wave | Esc: exit\r\n");
    }
}

bool parse_uint(const char* s, uint32_t& out) noexcept {
    while (*s == ' ') {
        ++s;
    }
    if (*s < '0' || *s > '9') {
        return false;
    }
    uint32_t val = 0U;
    while (*s >= '0' && *s <= '9') {
        val = (val * 10U) + static_cast<uint32_t>(*s - '0');
        ++s;
    }
    out = val;
    return true;
}

bool map_piano_key(char c, uint8_t base_oct, uint32_t& phase_inc_out, const char*& name_out) noexcept {
    uint8_t semi = 255U;
    uint8_t oct = base_oct;
    switch (c) {
        case 'a': semi = 0;  name_out = "C";  break;
        case 'w': semi = 1;  name_out = "C#"; break;
        case 's': semi = 2;  name_out = "D";  break;
        case 'e': semi = 3;  name_out = "D#"; break;
        case 'd': semi = 4;  name_out = "E";  break;
        case 'f': semi = 5;  name_out = "F";  break;
        case 't': semi = 6;  name_out = "F#"; break;
        case 'g': semi = 7;  name_out = "G";  break;
        case 'y': semi = 8;  name_out = "G#"; break;
        case 'h': semi = 9;  name_out = "A";  break;
        case 'u': semi = 10; name_out = "A#"; break;
        case 'j': semi = 11; name_out = "B";  break;
        case 'k': semi = 0;  oct = static_cast<uint8_t>(base_oct + 1U); name_out = "C+"; break;
        default: return false;
    }
    (void)semi;
    phase_inc_out = SynthEngine::note_phase_inc(semi, oct);
    return true;
}

void play_demo_track() noexcept {
    Uart2::write_str("\r\nPlaying demo track (press any key to stop)...\r\n");
    for (const auto& step : kDemoTrack) {
        if (step.semitone != 255U) {
            const uint32_t inc = SynthEngine::note_phase_inc(step.semitone, step.octave);
            (void)g_cmd_queue.try_push({SynthCmdType::NoteOn, inc});
        }
        const uint32_t start = g_ms_ticks.load(std::memory_order_relaxed);
        while ((g_ms_ticks.load(std::memory_order_relaxed) - start) < step.duration_ms) {
            char abort_ch = '\0';
            if (Uart2::try_getc(abort_ch)) {
                (void)g_cmd_queue.try_push({SynthCmdType::AllNotesOff, 0U});
                Uart2::write_str("Stopped.\r\n");
                return;
            }
        }
    }
}

void handle_command(const char* line, Mode& mode, uint8_t octave) noexcept {
    if (line[0] == '\0') {
        return;
    }
    if (std::strcmp(line, ":m") == 0 || std::strcmp(line, "/music") == 0) {
        mode = Mode::Play;
        return;
    }
    if (std::strncmp(line, ":vib", 4) == 0) {
        uint32_t val = 0U;
        if (parse_uint(line + 4, val) && val <= 100U) {
            (void)g_cmd_queue.try_push({SynthCmdType::SetVib, val});
            Uart2::write_str("\r\nvibrato = ");
            Uart2::write_int(static_cast<int32_t>(val));
        } else {
            Uart2::write_str("\r\nusage: :vib <0..100>");
        }
        return;
    }
    if (std::strncmp(line, ":filt", 5) == 0) {
        uint32_t val = 0U;
        if (parse_uint(line + 5, val) && val >= 1U && val <= 255U) {
            (void)g_cmd_queue.try_push({SynthCmdType::SetFilt, val});
            Uart2::write_str("\r\nfilter cutoff = ");
            Uart2::write_int(static_cast<int32_t>(val));
        } else {
            Uart2::write_str("\r\nusage: :filt <1..255>");
        }
        return;
    }
    if (std::strncmp(line, ":wave", 5) == 0) {
        const char* arg = line + 5;
        while (*arg == ' ') {
            ++arg;
        }
        if (std::strcmp(arg, "sq") == 0) {
            (void)g_cmd_queue.try_push({SynthCmdType::SetWave, 0U});
            Uart2::write_str("\r\nwave = square");
        } else if (std::strcmp(arg, "tri") == 0) {
            (void)g_cmd_queue.try_push({SynthCmdType::SetWave, 1U});
            Uart2::write_str("\r\nwave = triangle");
        } else if (std::strcmp(arg, "saw") == 0) {
            (void)g_cmd_queue.try_push({SynthCmdType::SetWave, 2U});
            Uart2::write_str("\r\nwave = sawtooth");
        } else {
            Uart2::write_str("\r\nusage: :wave <sq|tri|saw>");
        }
        return;
    }
    if (std::strcmp(line, ":play") == 0) {
        play_demo_track();
        return;
    }
    if (std::strcmp(line, ":stat") == 0) {
        Uart2::write_str("\r\nTIM3 ISR cycles: last=");
        Uart2::write_int(static_cast<int32_t>(DwtProfiler::last_cycles()));
        Uart2::write_str(" max=");
        Uart2::write_int(static_cast<int32_t>(DwtProfiler::max_cycles()));
        Uart2::write_str(" / ");
        Uart2::write_int(static_cast<int32_t>(AudioPwm::kIsrBudgetCycles));
        Uart2::write_str(" budget");
        return;
    }
    if (std::strcmp(line, ":help") == 0) {
        Uart2::write_str("\r\ncommands: :m | /music | :vib <0..100> | :filt <1..255> | :wave <sq|tri|saw> | :play | :stat");
        return;
    }

    Uart2::write_str("\r\nE492: Not a synth command (try :help or :m)");
    (void)octave;
}

} // namespace

extern "C" void SysTick_Handler() {
    g_ms_ticks.fetch_add(1U, std::memory_order_relaxed);
}

extern "C" void TIM3_IRQHandler() {
    if ((TIM3->SR & TIM_SR_UIF) != 0U) {
        TIM3->SR = ~TIM_SR_UIF;
        const uint32_t t0 = DwtProfiler::now();

        SynthCmd cmd{};
        while (g_cmd_queue.try_pop(cmd)) {
            g_synth.apply_cmd(cmd);
        }

        AudioPwm::write_sample(g_synth.render_sample());
        DwtProfiler::record_isr_cycles(DwtProfiler::now() - t0);
    }
}

int main() {
    Uart2::init();
    DwtProfiler::init();
    AudioPwm::init();

    // 1 kHz SysTick system clock (lower priority than TIM3 audio ISR)
    SysTick_Config(16000U);
    NVIC_SetPriority(SysTick_IRQn, 3U);

    Uart2::write_str("\r\n=== synth-m4 | 3-Voice DDS Bare-Metal Synthesizer ===\r\n");
    Uart2::write_str("Type :m or /music for live keyboard mode, :help for commands.\r\n");

    // Startup power chord (C5 + G5)
    (void)g_cmd_queue.try_push({SynthCmdType::NoteOn, SynthEngine::note_phase_inc(0, 5)});
    (void)g_cmd_queue.try_push({SynthCmdType::NoteOn, SynthEngine::note_phase_inc(7, 5)});

    Mode mode = Mode::Normal;
    uint8_t octave = 5U; // Octave 5 hits the piezo's loudest acoustic band
    char cmd_buf[48]{};
    std::size_t cmd_len = 0U;

    print_prompt(mode, octave);

    while (true) {
        char c = '\0';
        if (!Uart2::try_getc(c)) {
            continue;
        }

        if (mode == Mode::Normal) {
            if (c == '\r' || c == '\n') {
                cmd_buf[cmd_len] = '\0';
                handle_command(cmd_buf, mode, octave);
                cmd_len = 0U;
                print_prompt(mode, octave);
            } else if ((c == '\b' || c == 0x7F) && cmd_len > 0U) {
                --cmd_len;
                Uart2::write_str("\b \b");
            } else if (c >= 0x20 && c < 0x7F && (cmd_len + 1U) < sizeof(cmd_buf)) {
                cmd_buf[cmd_len++] = c;
                Uart2::putc(c);
            }
            continue;
        }

        // PLAY mode: single-keystroke unbuffered synth
        if (c == 0x1B) {
            // Distinguish standalone Esc from multi-byte ANSI arrow sequences (Esc + '[')
            delay_ms(3U);
            char seq = '\0';
            if (Uart2::try_getc(seq)) {
                while (Uart2::try_getc(seq)) {}
                continue;
            }
            (void)g_cmd_queue.try_push({SynthCmdType::AllNotesOff, 0U});
            mode = Mode::Normal;
            print_prompt(mode, octave);
            continue;
        }

        const char lower = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (lower == 'z' && octave > 2U) {
            --octave;
            Uart2::write_str("[oct=");
            Uart2::write_int(octave);
            Uart2::write_str("] ");
            continue;
        }
        if (lower == 'x' && octave < 6U) {
            ++octave;
            Uart2::write_str("[oct=");
            Uart2::write_int(octave);
            Uart2::write_str("] ");
            continue;
        }
        if (lower == '1' || lower == '2' || lower == '3') {
            const uint32_t w = static_cast<uint32_t>(lower - '1');
            (void)g_cmd_queue.try_push({SynthCmdType::SetWave, w});
            Uart2::write_str(w == 0U ? "[sq] " : (w == 1U ? "[tri] " : "[saw] "));
            continue;
        }

        uint32_t inc = 0U;
        const char* note_name = nullptr;
        if (map_piano_key(lower, octave, inc, note_name)) {
            (void)g_cmd_queue.try_push({SynthCmdType::NoteOn, inc});
            Uart2::write_str(note_name);
            Uart2::putc(' ');
        }
    }
}