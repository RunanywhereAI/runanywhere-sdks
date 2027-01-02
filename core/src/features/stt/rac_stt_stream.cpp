/**
 * @file rac_stt_stream.cpp
 * @brief Implementation of the lifecycle-owned proto-byte STT stream ABI
 *        declared in `rac_stt_stream.h`.
 *
 * Mirrors `rac_llm_stream.cpp` exactly:
 *   - Per-handle CallbackSlot registry guarded by a mutex.
 *   - Session map indexed by monotonically-increasing 64-bit ids that the
 *     lifecycle manager owns. start() seeds a session, stop()/cancel()
 *     tear it down. Component load/unload/reset/destroy closes a private
 *     start gate, cancels every session for that handle, and drains provider
 *     work before mutating the model lifecycle.
 *   - dispatch_stt_stream_event() is invoked by stt_component.cpp and
 *     the streaming engines to emit serialized STTStreamEvent bytes.
 *
 * MVP scope:
 *   - Callback registration, session create/stop/cancel, and the dispatch
 *     helper are fully wired.
 *   - feed_audio_proto forwards the audio chunk bytes to
 *     rac_stt_component_transcribe_stream(). The bridging callback
 *     translates per-chunk partial / final emissions into
 *     STTStreamEvent proto bytes via dispatch_stt_stream_event().
 *     Backends that handle each chunk as a fresh transcription will see
 *     per-chunk partial+final pairs; backends that buffer internally will
 *     see streaming partials as expected.
 */

#include "rac/features/stt/rac_stt_stream.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "features/common/rac_stream_registry_internal.h"
#include "features/stt/rac_stt_stream_internal.h"
#include "features/stt/stt_transcript_text.h"
#include "rac/core/rac_audio_utils.h"
#include "rac/core/rac_logger.h"
#include "rac/features/stt/rac_stt_component.h"
#include "rac/features/stt/rac_stt_types.h"
#include "rac/foundation/rac_proto_adapters.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "sdk_events.pb.h"
#include "stt_options.pb.h"

#include "infrastructure/events/sdk_event_publish.h"
#endif

namespace {

// Lift the voice_agent in_flight quiesce pattern
// to the STT proto-byte dispatcher. See rac_llm_stream.cpp and
// rac_vlm_proto_abi.cpp for the canonical reference; this guards
// dispatch_stt_stream_event so destroy/teardown can spin-wait until any
// in-flight slot.fn() returns before freeing user_data.
std::atomic<int> g_in_flight{0};
thread_local int g_dispatch_depth = 0;

enum class SessionTermination {
    kActive,
    kStop,
    kCancel,
};

// ---------------------------------------------------------------------------
// Fallback endpointing for one-shot engines (Whisper via Sherpa, QHexRT).
//
// These backends leave the persistent stream_* slots unimplemented, so commons
// has to decide for itself when the speaker has finished a phrase and hand the
// recognizer one whole utterance. Two properties matter, and getting either
// wrong looks identical from the app: the transcript is empty or reads as an
// engine marker rather than words.
//
//   - The clock has to be in real time. Every duration below is milliseconds of
//     the caller's audio, derived from the session's sample rate. Every SDK
//     resamples its capture to 16 kHz today, but a component configured for a
//     different rate would otherwise clock every threshold here by the ratio
//     between the two — closing utterances mid-word and handing the recognizer
//     fragments too short to be words.
//   - The clip handed over has to keep the whole phrase in it — the onset that
//     preceded the energy gate opening, and the trailing silence. A recognizer
//     given a mid-word fragment answers with a marker, not with words.
//
// The speech test is an ADAPTIVE floor, tracked per session. It used to be one
// fixed absolute RMS (0.01, i.e. -40 dBFS), which is wrong in both directions and
// was the reason Live transcription returned nothing at all: a capture quieter
// than -40 dBFS RMS — a distant or low-gain microphone, or a virtual/loopback
// input — never opened the gate, so no utterance was ever handed to the
// recognizer and the app had to report "no speech" for a recording that batch
// mode transcribed word-perfectly. In the other direction, a room whose ambient
// already exceeded the fixed number never read as silence, so the endpoint only
// fired at kFallbackMaxUtteranceMs.
//
// What discriminates speech from a room is the RATIO to that room, not an
// absolute level, so the threshold is:
//
//     max(kFallbackNoiseFloorRms, ambient_rms * kFallbackAmbientMultiplier)
//
// The absolute term is now only a digital-silence guard (~-70 dBFS, a few LSBs of
// 16-bit) so a muted or absent input device cannot be mistaken for speech; the
// ratio term is what actually decides.
//
// Adaptation avoids both traps called out by the two existing shapes in this
// codebase (the voice-agent segmenter in voice_agent_feed_abi.cpp, which cannot
// raise its floor once latched, and the energy VAD's calibration phase in
// features/vad/energy_vad.cpp, which spends frames before the gate may open):
//
//   - the estimate is built from the loudest of the first kFallbackFloorWarmupFrames
//     frames and the gate stays shut until then, so it is never relative to a
//     room nobody has measured. When that window turns out to have been speech,
//     the phrase is kept from its start; see open_phrase_from_warmup.
//   - while the gate is shut it tracks two-sided (down faster than up), so a
//     room that is merely quiet-to-normal is learned within a second and its
//     silence becomes detectable, which is what makes the endpoint fire.
//   - during an utterance it is FROZEN, so nothing the speaker does — neither a
//     loud syllable nor an inter-word pause — can move the bar their own phrase
//     is being judged against.
//
// REMAINING WEAKNESS: a speaker already talking through the warm-up trains the
// estimate on their own voice. That is noticed by the first gap between their
// words, so it still costs the head of the phrase when none comes within
// kFallbackHoldStartMs, or when the voice is less than kFallbackWarmupSpeechRatio
// above the room.
// ---------------------------------------------------------------------------
constexpr int kFallbackFrameMs = 100;
// Speech evidence required before a closed window is worth an inference.
constexpr int kFallbackMinSpeechMs = 300;
constexpr int kFallbackEndSilenceMs = 800;
constexpr int kFallbackMaxUtteranceMs = 15000;
// Bounds on a caller-supplied STTOptions.silence_duration_ms. Below ~200 ms an
// inter-word pause closes the utterance; above the max cap the endpoint would
// never fire before the duration cap does.
constexpr int kFallbackMinEndSilenceMs = 200;
constexpr int kFallbackMaxEndSilenceMs = 5000;
// Digital-silence guard only — see the adaptive-floor note above. -72 dBFS, the
// same physical quantity as kSpeechRmsFloor in
// features/voice_agent/voice_agent_feed_abi.cpp; keep the two in step.
constexpr float kFallbackNoiseFloorRms = 0.00025f;
// How far above the tracked room level a frame must sit to read as speech.
//
// 2.2 (6.8 dB), the same ratio the voice-agent segmenter uses for the same
// decision on the same signal (kSpeechFloorMultiplier in
// features/voice_agent/voice_agent_feed_abi.cpp). It was 3.0 (9.5 dB), which is
// simply above what an ordinary room leaves between itself and a talker:
// measured in-app on the Android emulator, a room at 0.03004 put the 3.0 gate at
// 0.09013 while the loudest frame of a clearly audible sentence reached 0.07873,
// so eight seconds of speech produced no window at all. Two different ratios for
// one physical test were an inconsistency as much as a mistuning — this file
// already keeps kFallbackNoiseFloorRms in step with its voice-agent counterpart
// for the same reason, and 2.2 is the one of the two with measurements behind
// it. A gate is meant to be sensitive; kFallbackMinSpeechMs is what decides
// whether what came through was worth an inference.
constexpr float kFallbackAmbientMultiplier = 2.2f;
// Per-frame EMA rates for the tracked room level. Falling faster than it rises
// keeps the estimate near the quiet recent audio rather than near the speech.
//
// The fall was 0.5 — half the remaining gap per 100 ms frame, which reaches the
// bottom of any dip in three or four frames and so tracks the room's MINIMUM
// rather than the room. A gate set 3x above a minimum sits below the room's own
// mean, which is how ambience came to read as speech (see
// update_fallback_ambient for the in-app measurement). 0.20 is the rate the
// voice-agent segmenter arrived at against the same problem
// (kNoiseFloorFall in features/voice_agent/voice_agent_feed_abi.cpp): still
// about a second to follow a room that really does go quiet, without settling
// onto its floor.
constexpr float kFallbackAmbientFallRate = 0.20f;
constexpr float kFallbackAmbientRiseRate = 0.05f;
// Retained pre-speech audio, so the consonant that opened the phrase is still
// in the buffer by the time the energy gate agrees it was speech.
constexpr size_t kFallbackPreRollFrames = 5;
// Frames the room estimate must observe before the gate may open at all, taking
// the LOUDEST of them as the estimate.
//
// A capture graph does not deliver its steady state immediately, so the first
// frame is not the room — it is the input still coming up. Measured in-app on
// the Android emulator: the first frame read 0.00726 (-42.8 dBFS) and the feed
// then settled some 10 dB louder, so a floor seeded from that one frame put the
// gate below the room it was supposed to be above and 110 frames of ambience out
// of 150 read as speech. Listening before judging costs nothing — nobody has
// begun a sentence in the first moments of a stream — and the loudest frame is
// the safe choice of the window: over-estimating the room only costs a beat of
// deafness while the fall tracker walks the estimate down, whereas
// under-estimating it is the failure above. Same rule, same window, and for the
// same measured reason as kFloorWarmupFrames in
// features/voice_agent/voice_agent_feed_abi.cpp.
constexpr int kFallbackFloorWarmupFrames = 8;
// How long the audio is kept from the start of the session while the warm-up may
// still turn out to have been speech.
constexpr int kFallbackHoldStartMs = 5000;
// How far above the gaps that follow it the start must be to count as speech.
// Well above kFallbackAmbientMultiplier, so an uneven room does not.
constexpr float kFallbackWarmupSpeechRatio = 4.0f;
// How long the gate may stay shut before the session says what it is measuring.
//
// "Live transcription produced nothing" is the single most reported failure of
// this segmenter and, until now, the least diagnosable: every threshold here is
// relative to a room level that nothing outside this file can see, so a gate
// that never opens is indistinguishable from a dead microphone, a missing
// model, or a broken callback chain. One line, once per shut stretch, turns
// that into a measurement. Matched to kSilentInputWarnMs in
// features/voice_agent/voice_agent_feed_abi.cpp, which answers the same
// question for the voice agent's segmenter.
constexpr int kFallbackGateShutWarnMs = 8000;

// Feed/provider calls and callback dispatches outlive the short critical
// sections protecting g_sessions(). Keep their lifetime state separately so a
// stop/cancel can close the session, wait for external callers, or defer
// cleanup when invoked re-entrantly from the session's own callback.
struct StreamOperationState {
    std::mutex mutex;
    std::condition_variable cv;
    SessionTermination termination = SessionTermination::kActive;
    bool drop_events = false;
    bool cleanup_deferred = false;
    bool cleanup_claimed = false;
    bool cleanup_finished = false;
    size_t in_flight_feeds = 0;
    size_t in_flight_dispatches = 0;
    rac_handle_t backend_stream_handle = nullptr;
    bool backend_stream_unsupported = false;
};

struct StreamSession {
    rac_handle_t handle = nullptr;
    std::string request_id;
    std::atomic<bool> is_cancelled{false};
    // Cached language code from STTOptions; nullptr means use defaults.
    // String storage owned by the session so the rac_stt_options_t we
    // build per feed_audio_proto can borrow it safely.
    std::string language;
    int32_t sample_rate = 16000;
    rac_audio_format_enum_t audio_format = RAC_AUDIO_FORMAT_PCM;
    // The public streaming feed ABI accepts raw signed 16-bit little-endian
    // PCM only. Keep this separate from audio_format because proto-only
    // containers such as OGG/M4A have no corresponding C enum and must never
    // be silently collapsed to PCM.
    bool accepts_raw_pcm_s16le = true;
    bool enable_punctuation = true;
    bool enable_diarization = false;
    int32_t max_speakers = 0;
    bool enable_timestamps = true;
    bool detect_language = false;
    // Per-session backend recognizer handle. Lazily created on the
    // first accepted audio chunk via the new stream_create vtable slot.
    // Backends that don't implement the slot leave this nullptr and
    // rac_stt_stream_feed_audio_proto uses the one-shot per-chunk
    // transcribe_stream engine path.
    std::shared_ptr<StreamOperationState> operations = std::make_shared<StreamOperationState>();
    // Fallback endpointing for engines (QHexRT/Whisper) that expose only
    // one-shot transcription. Feeding each 100 ms mic chunk as a fresh
    // inference produces empty text and an unbounded queue; keep a bounded
    // utterance here and invoke the backend only at an endpoint/final flush.
    std::vector<uint8_t> fallback_frame_accum;
    std::vector<uint8_t> fallback_utterance;
    bool fallback_in_speech = false;
    int fallback_speech_ms = 0;
    int fallback_silence_ms = 0;
    // Tracked room level for the adaptive speech gate. Seeded at 0 so the very
    // first frame can already read as speech; see the adaptive-floor note above.
    float fallback_ambient_rms = 0.0f;
    // Frames the room estimate has observed so far. Until this reaches
    // kFallbackFloorWarmupFrames the estimate is still being built and the gate
    // stays shut — a threshold relative to a room nobody has measured yet is
    // not a threshold.
    int fallback_warmup_frames = 0;
    // Levels of all frames since the start, and whether fallback_utterance still
    // holds those frames; see open_phrase_from_warmup.
    std::vector<float> fallback_start_levels;
    bool fallback_holding_start = true;
    // The room estimate came from gaps and no pause has confirmed it yet.
    bool fallback_room_from_gaps = false;
    // How long the gate has been shut, and the loudest frame seen during that
    // stretch, so the "heard nothing" report carries a measurement rather than
    // an adjective. Reported at most once per shut stretch.
    int fallback_gate_shut_ms = 0;
    float fallback_gate_shut_peak = 0.0f;
    bool fallback_gate_shut_reported = false;
    // Trailing silence that closes an utterance, from STTOptions
    // .silence_duration_ms when the caller set it.
    int fallback_endpoint_silence_ms = kFallbackEndSilenceMs;
    // Session aggregates for the ONE telemetry summary emitted at stop —
    // per-chunk events are PUBLIC-only so a live session does not produce a
    // telemetry row (and an HTTP flush) per chunk.
    int64_t started_at_ms = 0;
    uint64_t chunks_fed = 0;
    uint64_t audio_bytes = 0;
};

// Identifies a stop/cancel invoked from the currently executing callback. Such
// a call cannot synchronously wait for its own dispatch/feed without deadlock;
// the last operation guard owns deferred cleanup instead.
#if defined(RAC_HAVE_PROTOBUF)
thread_local uint64_t g_dispatching_session_id = 0;
thread_local uint64_t g_draining_stop_session_id = 0;

class StopDrainDispatchScope {
   public:
    explicit StopDrainDispatchScope(uint64_t session_id) : previous_(g_draining_stop_session_id) {
        g_draining_stop_session_id = session_id;
    }
    ~StopDrainDispatchScope() { g_draining_stop_session_id = previous_; }

   private:
    uint64_t previous_;
};
#endif

std::mutex& g_mu() {
    static std::mutex m;
    return m;
}

std::unordered_map<rac_handle_t, rac::stream::CallbackSlot<rac_stt_stream_proto_callback_fn>>&
g_slots() {
    static std::unordered_map<rac_handle_t,
                              rac::stream::CallbackSlot<rac_stt_stream_proto_callback_fn>>
        m;
    return m;
}

std::unordered_map<uint64_t, StreamSession>& g_sessions() {
    static std::unordered_map<uint64_t, StreamSession> m;
    return m;
}

struct StreamComponentState {
    bool accepting_sessions = true;
    uint64_t owner_id = 0;
    uint64_t stream_epoch = 0;
};

std::unordered_map<rac_handle_t, StreamComponentState>& g_stream_components() {
    static std::unordered_map<rac_handle_t, StreamComponentState> m;
    return m;
}

uint64_t& g_next_component_generation() {
    static uint64_t generation = 0;
    return generation;
}

uint64_t next_component_generation_locked() {
    uint64_t& generation = g_next_component_generation();
    ++generation;
    if (generation == 0) {
        ++generation;
    }
    return generation;
}

std::condition_variable& g_stream_component_cv() {
    static std::condition_variable cv;
    return cv;
}

rac::stt::StopFlushAdmissionTestHook& g_stop_flush_admission_test_hook() {
    static rac::stt::StopFlushAdmissionTestHook hook = nullptr;
    return hook;
}

void*& g_stop_flush_admission_test_user_data() {
    static void* user_data = nullptr;
    return user_data;
}

thread_local std::vector<rac_handle_t> g_stream_teardown_stack;

bool current_thread_owns_stream_teardown(rac_handle_t handle) {
    return std::find(g_stream_teardown_stack.begin(), g_stream_teardown_stack.end(), handle) !=
           g_stream_teardown_stack.end();
}

void release_current_thread_stream_teardown(rac_handle_t handle) {
    const auto it =
        std::find(g_stream_teardown_stack.rbegin(), g_stream_teardown_stack.rend(), handle);
    if (it != g_stream_teardown_stack.rend()) {
        g_stream_teardown_stack.erase(std::next(it).base());
    }
}

int32_t fallback_sample_rate(const StreamSession& session) {
    return session.sample_rate > 0 ? session.sample_rate : RAC_STT_DEFAULT_SAMPLE_RATE;
}

size_t fallback_frame_bytes(const StreamSession& session) {
    return (static_cast<size_t>(fallback_sample_rate(session)) *
            static_cast<size_t>(kFallbackFrameMs) / 1000U) *
           sizeof(int16_t);
}

// Milliseconds of audio held in @p bytes at the session's sample rate.
int fallback_duration_ms(const StreamSession& session, size_t bytes) {
    const size_t bytes_per_second =
        static_cast<size_t>(fallback_sample_rate(session)) * sizeof(int16_t);
    if (bytes_per_second == 0) {
        return 0;
    }
    return static_cast<int>(bytes * 1000U / bytes_per_second);
}

float fallback_frame_rms(const uint8_t* bytes, size_t size) {
    const size_t count = size / sizeof(int16_t);
    if (!bytes || count == 0)
        return 0.0f;
    std::vector<float> normalized(count);
    for (size_t i = 0; i < count; ++i) {
        int16_t raw_sample = 0;
        // The byte accumulator has byte alignment, so read without an
        // unaligned int16_t reinterpret_cast.
        std::memcpy(&raw_sample, bytes + i * sizeof(int16_t), sizeof(raw_sample));
        normalized[i] = static_cast<float>(raw_sample) / RAC_AUDIO_PCM16_SCALE;
    }
    float rms = 0.0f;
    if (rac_audio_compute_rms(normalized.data(), count, &rms) != RAC_SUCCESS)
        return 0.0f;
    return rms;
}

void reset_fallback_utterance(StreamSession& session) {
    session.fallback_utterance.clear();
    session.fallback_in_speech = false;
    session.fallback_speech_ms = 0;
    session.fallback_silence_ms = 0;
    // fallback_ambient_rms deliberately survives: the room does not change
    // because one phrase ended, and re-seeding it to zero every utterance would
    // make the second phrase in a noisy room behave like the first.
}

// Level a frame must reach to count as speech, given the room tracked so far.
float fallback_speech_threshold(const StreamSession& session) {
    return std::max(kFallbackNoiseFloorRms,
                    session.fallback_ambient_rms * kFallbackAmbientMultiplier);
}

// Fold one frame's level into the tracked room estimate. While the gate is shut
// this tracks both ways; inside an utterance it may only fall, so a speaker
// cannot raise the gate on themselves mid-phrase.
void update_fallback_ambient(StreamSession& session, float level) {
    // Frozen while the gate is open: an utterance is judged against the room as
    // it was measured BEFORE the speaker started, and nothing inside the
    // utterance may move that bar.
    //
    // The previous rule let it keep tracking downwards mid-utterance, on the
    // theory that inter-word pauses would pull an over-estimated floor back to
    // the truth. What it actually built was a ratchet: an EMA that may only fall
    // is a running MINIMUM, and a room is not a constant. Measured in-app on the
    // Android emulator, one 15 s window reported `room 0.00206, gate 0.00617,
    // speech 14900 ms` — the estimate had collapsed onto the quietest frame it
    // had ever seen (-53.7 dBFS) while the room went on delivering more than
    // three times that, so ordinary room tone read as speech on 149 frames out
    // of 150, the trailing-silence endpoint could not fire, and the 15 s
    // duration cap became the only way a window ever closed. Freezing is what
    // the voice-agent segmenter does with its own floor
    // (features/voice_agent/voice_agent_feed_abi.cpp, "Only adapt the floor
    // while idle"), for exactly this reason.
    if (session.fallback_in_speech) {
        return;
    }
    const bool falling = level < session.fallback_ambient_rms;
    const float rate = falling ? kFallbackAmbientFallRate : kFallbackAmbientRiseRate;
    session.fallback_ambient_rms += (level - session.fallback_ambient_rms) * rate;
}

// Level of the gaps between words: the second quietest frame, since one quiet
// frame alone can be a dropout.
float gap_level(std::vector<float> levels) {
    std::nth_element(levels.begin(), levels.begin() + 1, levels.end());
    return levels[1];
}

// Open the utterance from the start of the session when the warm-up measured a
// speaker instead of the room. The gaps between their words show the real room.
// Only frames after the loudest one are looked at, so a capture that is silent
// before it comes up is not taken for a gap.
bool open_phrase_from_warmup(StreamSession& session) {
    const std::vector<float>& levels = session.fallback_start_levels;
    if (levels.size() < static_cast<size_t>(kFallbackFloorWarmupFrames)) {
        return false;
    }
    const auto warmup_end = levels.begin() + kFallbackFloorWarmupFrames;
    const std::vector<float> after(std::max_element(levels.begin(), warmup_end), levels.end());
    if (after.size() < 3) {
        return false;
    }
    const float room = gap_level(after);

    const float speech_level = std::max(kFallbackNoiseFloorRms, room * kFallbackWarmupSpeechRatio);
    // Speech is loud most of the time, or, for a single word before a pause,
    // without a break for as long as any phrase has to be. A click is shorter,
    // and an uneven room only spikes.
    int loud_frames = 0;
    int run = 0;
    int longest_run = 0;
    for (const float level : levels) {
        run = level >= speech_level ? run + 1 : 0;
        loud_frames += run > 0 ? 1 : 0;
        longest_run = std::max(longest_run, run);
    }
    const bool started_in_warmup = *std::max_element(levels.begin(), warmup_end) >= speech_level;
    if (!started_in_warmup || (static_cast<size_t>(loud_frames) * 2 < levels.size() &&
                               longest_run * kFallbackFrameMs < kFallbackMinSpeechMs)) {
        return false;
    }

    session.fallback_ambient_rms = room;
    session.fallback_room_from_gaps = true;
    const float gate = fallback_speech_threshold(session);
    const auto last_speech =
        std::find_if(levels.rbegin(), levels.rend(), [gate](float level) { return level >= gate; });
    session.fallback_in_speech = true;
    session.fallback_speech_ms =
        static_cast<int>(std::count_if(levels.begin(), levels.end(),
                                       [gate](float level) { return level >= gate; })) *
        kFallbackFrameMs;
    session.fallback_silence_ms =
        static_cast<int>(last_speech - levels.rbegin()) * kFallbackFrameMs;
    session.fallback_gate_shut_ms = 0;
    session.fallback_gate_shut_peak = 0.0f;
    return true;
}

// Move the buffered utterance out to @p out_audio and rearm for the next one.
void take_fallback_utterance(StreamSession& session, std::string* out_audio) {
    out_audio->assign(reinterpret_cast<const char*>(session.fallback_utterance.data()),
                      session.fallback_utterance.size());
    reset_fallback_utterance(session);
}

bool feed_fallback_utterance(StreamSession& session, const uint8_t* audio_bytes, size_t audio_size,
                             bool is_final, std::string* out_audio) {
    const size_t frame_bytes = fallback_frame_bytes(session);
    const size_t pre_roll_bytes = frame_bytes * kFallbackPreRollFrames;
    if (frame_bytes == 0) {
        return false;
    }
    if (audio_bytes && audio_size > 0) {
        session.fallback_frame_accum.insert(session.fallback_frame_accum.end(), audio_bytes,
                                            audio_bytes + audio_size);
    }

    while (session.fallback_frame_accum.size() >= frame_bytes) {
        const uint8_t* frame = session.fallback_frame_accum.data();
        const float level = fallback_frame_rms(frame, frame_bytes);
        // Learn the room before judging it. During the warm-up the estimate is
        // the loudest frame seen so far and nothing may read as speech; see
        // kFallbackFloorWarmupFrames. The frames themselves are still buffered
        // below, so an onset that lands in this window is not lost.
        const bool warming_up = session.fallback_warmup_frames < kFallbackFloorWarmupFrames;
        if (warming_up) {
            ++session.fallback_warmup_frames;
            session.fallback_ambient_rms = std::max(session.fallback_ambient_rms, level);
        }
        // Classify against the room as it stands, then let this frame move the
        // room estimate — in that order, so a frame is never measured against a
        // floor it just raised.
        const bool is_speech = !warming_up && level >= fallback_speech_threshold(session);
        if (!warming_up) {
            update_fallback_ambient(session, level);
        }

        session.fallback_utterance.insert(session.fallback_utterance.end(), frame,
                                          frame + frame_bytes);
        session.fallback_frame_accum.erase(session.fallback_frame_accum.begin(),
                                           session.fallback_frame_accum.begin() +
                                               static_cast<std::ptrdiff_t>(frame_bytes));

        bool from_warmup = false;
        if (session.fallback_holding_start) {
            session.fallback_start_levels.push_back(level);
            from_warmup = !warming_up && open_phrase_from_warmup(session);
            session.fallback_holding_start =
                !from_warmup && !is_speech &&
                fallback_duration_ms(session, session.fallback_utterance.size()) <
                    kFallbackHoldStartMs;
        }

        if (!session.fallback_in_speech) {
            if (!session.fallback_holding_start &&
                session.fallback_utterance.size() > pre_roll_bytes) {
                const size_t excess = session.fallback_utterance.size() - pre_roll_bytes;
                session.fallback_utterance.erase(session.fallback_utterance.begin(),
                                                 session.fallback_utterance.begin() +
                                                     static_cast<std::ptrdiff_t>(excess));
            }
            if (is_speech) {
                session.fallback_in_speech = true;
                session.fallback_speech_ms = kFallbackFrameMs;
                session.fallback_silence_ms = 0;
                session.fallback_gate_shut_ms = 0;
                session.fallback_gate_shut_peak = 0.0f;
                session.fallback_gate_shut_reported = false;
                continue;
            }
            // Nothing has cleared the gate for a long time. Say what is being
            // measured against what, once, so a silent Live session is a
            // number and not a mystery. See kFallbackGateShutWarnMs.
            session.fallback_gate_shut_ms += kFallbackFrameMs;
            session.fallback_gate_shut_peak = std::max(session.fallback_gate_shut_peak, level);
            if (!session.fallback_gate_shut_reported &&
                session.fallback_gate_shut_ms >= kFallbackGateShutWarnMs) {
                session.fallback_gate_shut_reported = true;
                RAC_LOG_INFO("STT.Stream",
                             "no speech gate for %d ms: loudest frame %.5f, room %.5f, "
                             "gate %.5f",
                             session.fallback_gate_shut_ms,
                             static_cast<double>(session.fallback_gate_shut_peak),
                             static_cast<double>(session.fallback_ambient_rms),
                             static_cast<double>(fallback_speech_threshold(session)));
            }
            continue;
        }

        if (from_warmup) {
            // open_phrase_from_warmup has counted this frame already.
        } else if (is_speech) {
            session.fallback_speech_ms += kFallbackFrameMs;
            session.fallback_silence_ms = 0;
        } else {
            session.fallback_silence_ms += kFallbackFrameMs;
        }

        const int utterance_ms = fallback_duration_ms(session, session.fallback_utterance.size());
        if (session.fallback_silence_ms >= session.fallback_endpoint_silence_ms ||
            utterance_ms >= kFallbackMaxUtteranceMs) {
            // What the segmenter measured, once per closed window. Which of the
            // two conditions above fired is the single most useful fact about a
            // Live session: the trailing-silence endpoint means the room was
            // heard, the duration cap means it never was.
            RAC_LOG_INFO("STT.Stream",
                         "window closed: %d ms, speech %d ms, room %.5f, gate %.5f, by=%s, "
                         "kept=%d",
                         utterance_ms, session.fallback_speech_ms,
                         static_cast<double>(session.fallback_ambient_rms),
                         static_cast<double>(fallback_speech_threshold(session)),
                         session.fallback_silence_ms >= session.fallback_endpoint_silence_ms
                             ? "silence"
                             : "duration-cap",
                         session.fallback_speech_ms >= kFallbackMinSpeechMs ? 1 : 0);
            // A phrase that never paused may have been the room itself, above an
            // estimate that came from a short dip. Measure it over this window.
            if (session.fallback_room_from_gaps &&
                session.fallback_silence_ms < session.fallback_endpoint_silence_ms) {
                std::vector<float> levels;
                for (size_t at = 0; at + frame_bytes <= session.fallback_utterance.size();
                     at += frame_bytes) {
                    levels.push_back(
                        fallback_frame_rms(session.fallback_utterance.data() + at, frame_bytes));
                }
                const size_t recent = kFallbackHoldStartMs / kFallbackFrameMs;
                session.fallback_ambient_rms = gap_level(
                    {levels.end() - static_cast<std::ptrdiff_t>(std::min(levels.size(), recent)),
                     levels.end()});
            }
            session.fallback_room_from_gaps = false;
            if (session.fallback_speech_ms >= kFallbackMinSpeechMs) {
                take_fallback_utterance(session, out_audio);
                // Do not retain mic frames captured behind an expensive
                // one-shot inference; they are stale by the time it returns.
                session.fallback_frame_accum.clear();
                return true;
            }
            reset_fallback_utterance(session);
        }
    }

    if (is_final) {
        if (!session.fallback_frame_accum.empty()) {
            session.fallback_utterance.insert(session.fallback_utterance.end(),
                                              session.fallback_frame_accum.begin(),
                                              session.fallback_frame_accum.end());
            session.fallback_frame_accum.clear();
        }
        // The caller has stopped the stream and is waiting for their words, so
        // this is the last chance to say them. An open gate is enough on its own
        // here: mid-stream the kFallbackMinSpeechMs floor decides whether a
        // window is worth an inference, but at the end it must not also be what
        // decides a finished recording was not speech. A phrase whose energy
        // dipped below the threshold often enough to keep resetting
        // fallback_speech_ms is still a phrase, and dropping it left the speaker
        // with nothing and no explanation. Whether it contained words is the
        // recognizer's call, and a non-speech answer is already suppressed.
        //
        // A gate that never opened has nothing to hand over: all the buffer has
        // is ambient we already judged silent. Transcribing that would spend a
        // multi-second inference on every stop to produce a marker we would then
        // discard.
        if (session.fallback_in_speech && !session.fallback_utterance.empty()) {
            take_fallback_utterance(session, out_audio);
            return true;
        }
        reset_fallback_utterance(session);
    }
    return false;
}

// One allocator instance per TU keeps an independent id sequence; next() skips
// 0, reserved as the "invalid session" sentinel for SDK callers.
rac::stream::SessionIdAllocator g_session_ids;

#if defined(RAC_HAVE_PROTOBUF)
int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

#endif

}  // namespace

#if defined(RAC_HAVE_PROTOBUF)
namespace rac::stt {
// Forward declaration: implemented later in this same TU. Used by
// rac_stt_stream_feed_audio_proto() to emit PARTIAL / FINAL events.
// session_id correlates the emitted event with the originating session so
// concurrent sessions on the same component handle do not cross-pollinate
// request_ids. A session_id of 0 falls
// back to the legacy handle-scan path used by error emissions where the
// session context is not threaded.
void dispatch_stt_stream_event(rac_handle_t handle, runanywhere::v1::STTStreamEventKind kind,
                               const runanywhere::v1::STTPartialResult* partial,
                               const runanywhere::v1::STTOutput* final_output,
                               const char* error_message, int error_code, uint64_t session_id = 0);
}  // namespace rac::stt

namespace {

struct StreamBridgeContext {
    rac_handle_t handle;
    std::string language;
    uint64_t session_id;
    // Set on the one-shot fallback path, where one backend call transcribes one
    // segmenter utterance. The backend may report several finals for that single
    // utterance (Whisper decodes in segments), and a FINAL is the event every SDK
    // treats as "this is what the user said" — several of them for one phrase read
    // as the user having said it several times. Capture them here instead and let
    // transcribe_fallback_utterance publish exactly one.
    bool coalesce_final = false;
    std::string coalesced_final_text;
};

void dispatch_stream_result(const char* text, rac_bool_t is_final, void* opaque) {
    auto* context = static_cast<StreamBridgeContext*>(opaque);
    // An engine's own no-speech marker ([ Silence ], [Music], (wind)) is not a
    // transcription. Published as empty so every SDK renders its honest empty
    // state instead of showing engine internals as words the speaker said.
    const std::string spoken = rac::stt::transcript_for_display(text);
    bool publish_as_final = is_final == RAC_TRUE;
    if (publish_as_final && context->coalesce_final) {
        // Keep the last non-empty reading. A later segment that decodes to a
        // marker must not erase words an earlier one produced.
        if (!spoken.empty()) {
            context->coalesced_final_text = spoken;
        }
        // Still surface the text now, as a partial, so a live transcript keeps
        // updating while the remaining segments decode.
        publish_as_final = false;
    }
    runanywhere::v1::STTPartialResult partial;
    if (text) {
        partial.set_text(spoken);
    }
    partial.set_is_final(publish_as_final);
    if (!context->language.empty()) {
        partial.set_language(context->language);
    }

    if (publish_as_final) {
        runanywhere::v1::STTOutput final_output;
        if (text) {
            final_output.set_text(spoken);
        }
        if (!context->language.empty()) {
            final_output.set_language(context->language);
        }
        rac::stt::dispatch_stt_stream_event(
            context->handle, runanywhere::v1::STT_STREAM_EVENT_KIND_FINAL, &partial, &final_output,
            /*error_message=*/nullptr, /*error_code=*/0, context->session_id);
    } else {
        rac::stt::dispatch_stt_stream_event(
            context->handle, runanywhere::v1::STT_STREAM_EVENT_KIND_PARTIAL, &partial,
            /*final_output=*/nullptr, /*error_message=*/nullptr, /*error_code=*/0,
            context->session_id);
    }
}

rac_result_t transcribe_fallback_utterance(rac_handle_t component_handle, uint64_t session_id,
                                           const std::string& audio,
                                           const rac_stt_options_t& options) {
    if (!component_handle || audio.empty()) {
        return RAC_SUCCESS;
    }

    StreamBridgeContext context{.handle = component_handle,
                                .language = options.language ? options.language : "",
                                .session_id = session_id,
                                .coalesce_final = true};

    const rac_result_t rc = rac_stt_component_transcribe_stream(
        component_handle, audio.data(), audio.size(), &options, dispatch_stream_result, &context);
    if (rc != RAC_SUCCESS) {
        rac::stt::dispatch_stt_stream_event(component_handle,
                                            runanywhere::v1::STT_STREAM_EVENT_KIND_ERROR,
                                            /*partial=*/nullptr, /*final_output=*/nullptr,
                                            "STT streaming utterance failed", rc, session_id);
        return rc;
    }

    // One FINAL for the one utterance we handed over — and none at all when the
    // recognizer found no words in it. An empty FINAL is not the honest empty
    // state here the way it is for a batch transcription: mid-session it tells
    // every SDK "the user's last phrase was nothing", which wipes the transcript
    // the earlier phrases built up. Saying nothing leaves that text standing,
    // which is the truth — we heard sound, it was not speech.
    if (context.coalesced_final_text.empty()) {
        return rc;
    }
    runanywhere::v1::STTPartialResult partial;
    partial.set_text(context.coalesced_final_text);
    partial.set_is_final(true);
    runanywhere::v1::STTOutput final_output;
    final_output.set_text(context.coalesced_final_text);
    if (!context.language.empty()) {
        partial.set_language(context.language);
        final_output.set_language(context.language);
    }
    rac::stt::dispatch_stt_stream_event(
        component_handle, runanywhere::v1::STT_STREAM_EVENT_KIND_FINAL, &partial, &final_output,
        /*error_message=*/nullptr, /*error_code=*/0, session_id);
    return rc;
}

struct SessionCleanupSnapshot {
    rac_handle_t component_handle = nullptr;
    rac_handle_t backend_stream_handle = nullptr;
    std::string request_id;
    std::string language;
    int32_t sample_rate = 0;
    rac_audio_format_enum_t audio_format = RAC_AUDIO_FORMAT_PCM;
    bool detect_language = false;
    bool enable_punctuation = true;
    bool enable_diarization = false;
    int32_t max_speakers = 0;
    bool enable_timestamps = true;
    int64_t started_at_ms = 0;
    uint64_t chunks_fed = 0;
    uint64_t audio_bytes = 0;
    std::string final_utterance;
};

bool operations_quiescent(const StreamOperationState& state) {
    return state.in_flight_feeds == 0 && state.in_flight_dispatches == 0;
}

void publish_session_summary(const SessionCleanupSnapshot& snapshot,
                             SessionTermination termination) {
    if (snapshot.chunks_fed == 0) {
        return;
    }
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    runanywhere::v1::VoiceLifecycleEvent voice;
    voice.set_kind(termination == SessionTermination::kCancel
                       ? runanywhere::v1::VOICE_EVENT_KIND_STT_FAILED
                       : runanywhere::v1::VOICE_EVENT_KIND_STT_COMPLETED);
    if (snapshot.component_handle) {
        if (const char* model_id = rac_stt_component_get_model_id(snapshot.component_handle)) {
            voice.set_model_id(model_id);
        }
    }
    voice.set_is_streaming(true);
    voice.set_input_audio_bytes(static_cast<int32_t>(snapshot.audio_bytes));
    if (snapshot.started_at_ms > 0 && now_ms > snapshot.started_at_ms) {
        voice.set_duration_ms(now_ms - snapshot.started_at_ms);
    }
    if (!snapshot.language.empty()) {
        voice.set_language(snapshot.language);
    }
    if (snapshot.sample_rate > 0) {
        voice.set_sample_rate(snapshot.sample_rate);
    }
    rac::events::publish_with_session(runanywhere::v1::SDK_COMPONENT_STT,
                                      runanywhere::v1::EVENT_CATEGORY_STT, std::move(voice),
                                      snapshot.request_id.c_str());
}

// Called only by the thread that atomically claimed cleanup after all feeds and
// callback dispatches quiesced. A normal stop flushes either the buffered
// one-shot utterance or the persistent provider while the session remains
// addressable. Re-entrant stop/cancel cleanup cannot emit after the initiating
// callback returns, so it skips that optional flush.
rac_result_t finalize_terminated_session(uint64_t session_id,
                                         const std::shared_ptr<StreamOperationState>& state,
                                         bool allow_stop_flush) {
    SessionTermination termination = SessionTermination::kCancel;
    bool backend_stream_unsupported = false;
    {
        std::lock_guard<std::mutex> operation_lock(state->mutex);
        termination = state->termination;
        backend_stream_unsupported = state->backend_stream_unsupported;
    }

    SessionCleanupSnapshot snapshot;
    rac::stt::StopFlushAdmissionTestHook stop_flush_hook = nullptr;
    void* stop_flush_hook_user_data = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mu());
        auto it = g_sessions().find(session_id);
        if (it != g_sessions().end() && it->second.operations.get() == state.get()) {
            StreamSession& session = it->second;
            snapshot.component_handle = session.handle;
            snapshot.request_id = session.request_id;
            snapshot.language = session.language;
            snapshot.sample_rate = session.sample_rate;
            snapshot.audio_format = session.audio_format;
            snapshot.detect_language = session.detect_language;
            snapshot.enable_punctuation = session.enable_punctuation;
            snapshot.enable_diarization = session.enable_diarization;
            snapshot.max_speakers = session.max_speakers;
            snapshot.enable_timestamps = session.enable_timestamps;
            snapshot.started_at_ms = session.started_at_ms;
            snapshot.chunks_fed = session.chunks_fed;
            snapshot.audio_bytes = session.audio_bytes;
            if (allow_stop_flush && termination == SessionTermination::kStop &&
                backend_stream_unsupported) {
                (void)feed_fallback_utterance(session, nullptr, 0, true, &snapshot.final_utterance);
            }
        }
    }

    {
        std::lock_guard<std::mutex> operation_lock(state->mutex);
        snapshot.backend_stream_handle = state->backend_stream_handle;
        state->backend_stream_handle = nullptr;
    }

    const bool has_persistent_stop_candidate =
        allow_stop_flush && termination == SessionTermination::kStop &&
        !backend_stream_unsupported && snapshot.component_handle && snapshot.backend_stream_handle;
    if (!snapshot.final_utterance.empty() || has_persistent_stop_candidate) {
        std::lock_guard<std::mutex> lock(g_mu());
        stop_flush_hook = g_stop_flush_admission_test_hook();
        stop_flush_hook_user_data = g_stop_flush_admission_test_user_data();
    }

    if (stop_flush_hook) {
        stop_flush_hook(session_id, stop_flush_hook_user_data);
    }

    // A concurrent cancel that wins before this admission drops the pending
    // fallback utterance. Once admitted, the provider call is treated like any
    // other already-accepted work and cancellation waits for it to drain.
    bool run_fallback_stop_flush = false;
    bool run_persistent_stop_flush = false;
    if (!snapshot.final_utterance.empty() || has_persistent_stop_candidate) {
        std::lock_guard<std::mutex> operation_lock(state->mutex);
        if (state->termination == SessionTermination::kStop && !state->drop_events) {
            run_fallback_stop_flush = !snapshot.final_utterance.empty();
            run_persistent_stop_flush = has_persistent_stop_candidate;
        } else {
            snapshot.final_utterance.clear();
        }
    }

    rac_result_t flush_rc = RAC_SUCCESS;
    if (run_fallback_stop_flush) {
        rac_stt_options_t options = RAC_STT_OPTIONS_DEFAULT;
        options.language = snapshot.language.empty() ? nullptr : snapshot.language.c_str();
        options.detect_language = snapshot.detect_language ? RAC_TRUE : RAC_FALSE;
        options.enable_punctuation = snapshot.enable_punctuation ? RAC_TRUE : RAC_FALSE;
        options.enable_diarization = snapshot.enable_diarization ? RAC_TRUE : RAC_FALSE;
        options.max_speakers = snapshot.max_speakers;
        options.enable_timestamps = snapshot.enable_timestamps ? RAC_TRUE : RAC_FALSE;
        options.sample_rate = snapshot.sample_rate;
        options.audio_format = snapshot.audio_format;
        StopDrainDispatchScope drain_scope(session_id);
        flush_rc = transcribe_fallback_utterance(snapshot.component_handle, session_id,
                                                 snapshot.final_utterance, options);
    } else if (run_persistent_stop_flush) {
        StreamBridgeContext context{.handle = snapshot.component_handle,
                                    .language = snapshot.language,
                                    .session_id = session_id};
        StopDrainDispatchScope drain_scope(session_id);
        flush_rc = rac_stt_component_stream_feed_audio_chunk(
            snapshot.component_handle, snapshot.backend_stream_handle,
            /*samples=*/nullptr, /*count=*/0, dispatch_stream_result, &context);
        if (flush_rc != RAC_SUCCESS) {
            rac::stt::dispatch_stt_stream_event(
                snapshot.component_handle, runanywhere::v1::STT_STREAM_EVENT_KIND_ERROR,
                /*partial=*/nullptr, /*final_output=*/nullptr, "STT streaming finalization failed",
                flush_rc, session_id);
        }
    }

    // Close the dispatch gate before erasing the session or destroying its
    // provider handle. An explicit session id that is missing/closed is always
    // dropped by dispatch_stt_stream_event below.
    {
        std::lock_guard<std::mutex> operation_lock(state->mutex);
        state->drop_events = true;
        termination = state->termination;
    }
    {
        std::lock_guard<std::mutex> lock(g_mu());
        auto it = g_sessions().find(session_id);
        if (it != g_sessions().end() && it->second.operations.get() == state.get()) {
            g_sessions().erase(it);
        }
    }
    if (snapshot.component_handle && snapshot.backend_stream_handle) {
        (void)rac_stt_component_stream_destroy(snapshot.component_handle,
                                               snapshot.backend_stream_handle);
    }
    publish_session_summary(snapshot, termination);

    {
        std::lock_guard<std::mutex> operation_lock(state->mutex);
        state->cleanup_finished = true;
    }
    state->cv.notify_all();
    return termination == SessionTermination::kCancel ? RAC_SUCCESS : flush_rc;
}

void release_session_operation(uint64_t session_id,
                               const std::shared_ptr<StreamOperationState>& state, bool feed) {
    bool finalize_deferred = false;
    {
        std::lock_guard<std::mutex> operation_lock(state->mutex);
        size_t& count = feed ? state->in_flight_feeds : state->in_flight_dispatches;
        if (count > 0) {
            --count;
        }
        if (operations_quiescent(*state)) {
            state->cv.notify_all();
            if (state->cleanup_deferred && !state->cleanup_claimed) {
                state->cleanup_claimed = true;
                finalize_deferred = true;
            }
        }
    }
    if (finalize_deferred) {
        (void)finalize_terminated_session(session_id, state, /*allow_stop_flush=*/false);
    }
}

class FeedOperationGuard {
   public:
    FeedOperationGuard(uint64_t session_id, std::shared_ptr<StreamOperationState> state)
        : session_id_(session_id), state_(std::move(state)) {}
    ~FeedOperationGuard() {
        if (state_) {
            release_session_operation(session_id_, state_, /*feed=*/true);
        }
    }
    FeedOperationGuard(const FeedOperationGuard&) = delete;
    FeedOperationGuard& operator=(const FeedOperationGuard&) = delete;

   private:
    uint64_t session_id_;
    std::shared_ptr<StreamOperationState> state_;
};

class DispatchOperationGuard {
   public:
    DispatchOperationGuard(uint64_t session_id, std::shared_ptr<StreamOperationState> state)
        : session_id_(session_id), state_(std::move(state)) {}
    ~DispatchOperationGuard() {
        if (state_) {
            release_session_operation(session_id_, state_, /*feed=*/false);
        }
    }
    DispatchOperationGuard(const DispatchOperationGuard&) = delete;
    DispatchOperationGuard& operator=(const DispatchOperationGuard&) = delete;

   private:
    uint64_t session_id_;
    std::shared_ptr<StreamOperationState> state_;
};

class DispatchSessionScope {
   public:
    explicit DispatchSessionScope(uint64_t session_id) : previous_(g_dispatching_session_id) {
        g_dispatching_session_id = session_id;
    }
    ~DispatchSessionScope() { g_dispatching_session_id = previous_; }

   private:
    uint64_t previous_;
};

class DispatchDepthScope {
   public:
    DispatchDepthScope() { ++g_dispatch_depth; }
    ~DispatchDepthScope() { --g_dispatch_depth; }

    DispatchDepthScope(const DispatchDepthScope&) = delete;
    DispatchDepthScope& operator=(const DispatchDepthScope&) = delete;
};

rac_result_t terminate_stream_session(uint64_t session_id, SessionTermination requested) {
    std::shared_ptr<StreamOperationState> state;
    {
        std::lock_guard<std::mutex> lock(g_mu());
        auto it = g_sessions().find(session_id);
        if (it == g_sessions().end()) {
            return RAC_ERROR_INVALID_ARGUMENT;
        }
        it->second.is_cancelled.store(true, std::memory_order_release);
        state = it->second.operations;
    }

    const bool reentrant = g_dispatching_session_id == session_id;
    {
        std::unique_lock<std::mutex> operation_lock(state->mutex);
        if (state->termination == SessionTermination::kActive ||
            requested == SessionTermination::kCancel) {
            state->termination = requested;
        }
        if (requested == SessionTermination::kCancel || reentrant) {
            // Cancellation is fail-closed immediately. A re-entrant stop must
            // also suppress anything after its current callback because it
            // cannot wait for itself before returning.
            state->drop_events = true;
        }

        if (reentrant) {
            if (!state->cleanup_claimed) {
                state->cleanup_deferred = true;
            }
            return RAC_SUCCESS;
        }

        state->cv.wait(operation_lock,
                       [&] { return operations_quiescent(*state) || state->cleanup_claimed; });
        if (state->cleanup_claimed) {
            state->cv.wait(operation_lock, [&] { return state->cleanup_finished; });
            return RAC_SUCCESS;
        }
        state->cleanup_claimed = true;
    }

    const bool allow_stop_flush = requested == SessionTermination::kStop;
    return finalize_terminated_session(session_id, state, allow_stop_flush);
}

}  // namespace
#endif

namespace rac::stt {

void register_stream_component(rac_handle_t handle) {
    if (!handle) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_mu());
    const uint64_t owner_id = next_component_generation_locked();
    g_stream_components()[handle] = StreamComponentState{
        .accepting_sessions = true,
        .owner_id = owner_id,
        .stream_epoch = owner_id,
    };
}

void unregister_stream_component(rac_handle_t handle) {
    if (!handle) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mu());
        g_slots().erase(handle);
        g_stream_components().erase(handle);
    }
    release_current_thread_stream_teardown(handle);
    g_stream_component_cv().notify_all();
}

rac_result_t begin_stream_component_teardown(rac_handle_t handle) {
    if (!handle) {
        return RAC_ERROR_INVALID_HANDLE;
    }

    if (current_thread_owns_stream_teardown(handle)) {
        return RAC_ERROR_SERVICE_BUSY;
    }

#if defined(RAC_HAVE_PROTOBUF)
    std::vector<uint64_t> session_ids;
#endif
    {
        std::unique_lock<std::mutex> lock(g_mu());
        auto component = g_stream_components().find(handle);
        if (component == g_stream_components().end()) {
            return RAC_ERROR_INVALID_HANDLE;
        }
        const uint64_t owner_id = component->second.owner_id;
#if defined(RAC_HAVE_PROTOBUF)
        if (g_dispatching_session_id != 0) {
            auto dispatching = g_sessions().find(g_dispatching_session_id);
            if (dispatching != g_sessions().end() && dispatching->second.handle == handle) {
                // A callback cannot synchronously wait for its own feed and
                // dispatch to drain. Refuse the lifecycle mutation instead of
                // deadlocking or tearing the model down beneath that callback.
                return RAC_ERROR_SERVICE_BUSY;
            }
        }
#endif
        g_stream_component_cv().wait(lock, [&] {
            const auto current = g_stream_components().find(handle);
            return current == g_stream_components().end() || current->second.owner_id != owner_id ||
                   current->second.accepting_sessions;
        });
        component = g_stream_components().find(handle);
        if (component == g_stream_components().end() || component->second.owner_id != owner_id) {
            return RAC_ERROR_INVALID_HANDLE;
        }
        component->second.accepting_sessions = false;
        component->second.stream_epoch = next_component_generation_locked();
        g_stream_teardown_stack.push_back(handle);
#if defined(RAC_HAVE_PROTOBUF)
        for (const auto& [session_id, session] : g_sessions()) {
            if (session.handle == handle) {
                session_ids.push_back(session_id);
            }
        }
#endif
    }

#if defined(RAC_HAVE_PROTOBUF)
    for (uint64_t session_id : session_ids) {
        const rac_result_t rc = terminate_stream_session(session_id, SessionTermination::kCancel);
        if (rc != RAC_SUCCESS && rc != RAC_ERROR_INVALID_ARGUMENT) {
            end_stream_component_teardown(handle);
            return rc;
        }
    }
#endif
    return RAC_SUCCESS;
}

void end_stream_component_teardown(rac_handle_t handle) {
    if (!handle) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mu());
        auto component = g_stream_components().find(handle);
        if (component != g_stream_components().end()) {
            component->second.accepting_sessions = true;
        }
    }
    release_current_thread_stream_teardown(handle);
    g_stream_component_cv().notify_all();
}

void set_stop_flush_admission_test_hook(StopFlushAdmissionTestHook hook, void* user_data) {
    std::lock_guard<std::mutex> lock(g_mu());
    g_stop_flush_admission_test_hook() = hook;
    g_stop_flush_admission_test_user_data() = user_data;
}

bool stream_session_termination_started_for_testing(uint64_t session_id) {
#if !defined(RAC_HAVE_PROTOBUF)
    (void)session_id;
    return false;
#else
    std::lock_guard<std::mutex> lock(g_mu());
    const auto session = g_sessions().find(session_id);
    if (session == g_sessions().end()) {
        return false;
    }
    std::lock_guard<std::mutex> operation_lock(session->second.operations->mutex);
    return session->second.operations->termination != SessionTermination::kActive;
#endif
}

bool stream_session_cancel_requested_for_testing(uint64_t session_id) {
#if !defined(RAC_HAVE_PROTOBUF)
    (void)session_id;
    return false;
#else
    std::lock_guard<std::mutex> lock(g_mu());
    const auto session = g_sessions().find(session_id);
    if (session == g_sessions().end()) {
        return false;
    }
    std::lock_guard<std::mutex> operation_lock(session->second.operations->mutex);
    return session->second.operations->termination == SessionTermination::kCancel;
#endif
}

bool has_stream_callback_for_testing(rac_handle_t handle) {
    std::lock_guard<std::mutex> lock(g_mu());
    const auto slot = g_slots().find(handle);
    return slot != g_slots().end() && slot->second.fn != nullptr;
}

}  // namespace rac::stt

extern "C" {

rac_result_t rac_stt_set_stream_proto_callback(rac_handle_t handle,
                                               rac_stt_stream_proto_callback_fn callback,
                                               void* user_data) {
    if (handle == nullptr) {
        return RAC_ERROR_INVALID_HANDLE;
    }
    std::lock_guard<std::mutex> lock(g_mu());
    if (callback == nullptr) {
        g_slots().erase(handle);
    } else {
        const auto component = g_stream_components().find(handle);
        if (component == g_stream_components().end()) {
            return RAC_ERROR_INVALID_HANDLE;
        }
        if (!component->second.accepting_sessions) {
            return RAC_ERROR_SERVICE_BUSY;
        }
        g_slots()[handle] = rac::stream::CallbackSlot<rac_stt_stream_proto_callback_fn>{
            .fn = callback, .user_data = user_data, .seq = 0};
    }
    return RAC_SUCCESS;
}

rac_result_t rac_stt_unset_stream_proto_callback(rac_handle_t handle) {
    if (handle == nullptr) {
        return RAC_ERROR_INVALID_HANDLE;
    }
    std::lock_guard<std::mutex> lock(g_mu());
    g_slots().erase(handle);
    return RAC_SUCCESS;
}

// Public quiesce helper. Mirrors
// rac_vlm_proto_quiesce / rac_llm_proto_quiesce. Spin-waits until every
// in-flight dispatch_stt_stream_event invocation has returned. Callers
// freeing user_data registered via rac_stt_set_stream_proto_callback, or
// tearing down the STT component, MUST call this after the unset to avoid
// a use-after-free in the dispatch thread.
void rac_stt_proto_quiesce(void) {
    // A callback may unregister itself and quiesce re-entrantly. Its own
    // InFlightGuard cannot retire until that callback returns, so wait for all
    // *other* dispatches rather than spinning forever on the current stack.
    const int current_thread_dispatches = g_dispatch_depth;
    while (g_in_flight.load(std::memory_order_acquire) > current_thread_dispatches) {
        std::this_thread::yield();
    }
}

rac_result_t rac_stt_stream_start_proto(rac_handle_t handle, const uint8_t* options_proto_bytes,
                                        size_t options_proto_size, uint64_t* out_session_id) {
    if (handle == nullptr)
        return RAC_ERROR_INVALID_HANDLE;
    if (out_session_id == nullptr)
        return RAC_ERROR_NULL_POINTER;
    *out_session_id = 0;
    if (options_proto_size > 0 && options_proto_bytes == nullptr) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
#if !defined(RAC_HAVE_PROTOBUF)
    (void)options_proto_bytes;
    (void)options_proto_size;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    uint64_t component_owner_id = 0;
    uint64_t component_stream_epoch = 0;
    {
        std::lock_guard<std::mutex> lock(g_mu());
        const auto component = g_stream_components().find(handle);
        if (component == g_stream_components().end()) {
            return RAC_ERROR_INVALID_HANDLE;
        }
        if (!component->second.accepting_sessions) {
            return RAC_ERROR_SERVICE_BUSY;
        }
        component_owner_id = component->second.owner_id;
        component_stream_epoch = component->second.stream_epoch;
    }

    runanywhere::v1::STTOptions parsed;
    if (options_proto_size > 0 &&
        !parsed.ParseFromArray(options_proto_bytes, static_cast<int>(options_proto_size))) {
        return RAC_ERROR_DECODING_ERROR;
    }

    // Read before taking g_mu(): this takes the component mutex, and a backend
    // feed running under that same mutex dispatches events that take g_mu().
    const int32_t component_sample_rate = rac::stt::configured_stream_sample_rate(handle);

    const uint64_t id = g_session_ids.next();
    {
        std::lock_guard<std::mutex> lock(g_mu());
        const auto component = g_stream_components().find(handle);
        if (component == g_stream_components().end()) {
            return RAC_ERROR_INVALID_HANDLE;
        }
        if (component->second.owner_id != component_owner_id) {
            return RAC_ERROR_INVALID_HANDLE;
        }
        if (!component->second.accepting_sessions ||
            component->second.stream_epoch != component_stream_epoch) {
            return RAC_ERROR_SERVICE_BUSY;
        }
        StreamSession& s = g_sessions()[id];
        s.handle = handle;
        s.request_id = "stt-" + std::to_string(id);
        s.is_cancelled.store(false, std::memory_order_relaxed);
        s.started_at_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
        // Language is one BCP-47 string; unset/empty/"auto" = auto-detect.
        if (parsed.has_language() && !parsed.language().empty() && parsed.language() != "auto") {
            s.language = parsed.language();
        } else {
            s.detect_language = true;
        }
        s.enable_punctuation = parsed.enable_punctuation();
        s.enable_diarization = parsed.diarize();
        s.max_speakers = parsed.has_speakers_expected() ? parsed.speakers_expected() : 0;
        s.enable_timestamps = parsed.enable_word_timestamps();
        // Audio properties live on STTAudioSource, which the stream-start
        // request has no envelope for, so take the rate the component was
        // configured with rather than assuming 16 kHz.
        s.sample_rate = component_sample_rate;
        // The caller's endpoint preference, clamped to a range where it can
        // still separate phrases (too small closes on inter-word pauses) and
        // still fire before the duration cap (too large never closes).
        if (parsed.silence_duration_ms() > 0) {
            s.fallback_endpoint_silence_ms = std::clamp(
                parsed.silence_duration_ms(), kFallbackMinEndSilenceMs, kFallbackMaxEndSilenceMs);
        }
        // STTOptions.beam_size and .max_alternatives have no equivalent slots
        // on rac_stt_options_t today; backends that need them must surface
        // them through STTConfiguration.
    }
    *out_session_id = id;
    return RAC_SUCCESS;
#endif
}

rac_result_t rac_stt_stream_feed_audio_proto(uint64_t session_id, const uint8_t* audio_bytes,
                                             size_t audio_size) {
    if (session_id == 0)
        return RAC_ERROR_INVALID_ARGUMENT;
    if (audio_size > 0 && audio_bytes == nullptr)
        return RAC_ERROR_INVALID_ARGUMENT;

#if !defined(RAC_HAVE_PROTOBUF)
    (void)audio_bytes;
    (void)audio_size;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    // Snapshot session state under the lock — release before invoking the
    // long-running transcription so we don't hold g_mu() across user
    // callbacks. The session's request_id flows into each emitted event
    // through the bridging callback below.
    rac_handle_t component_handle = nullptr;
    std::string language_buffer;
    bool detect_language = false;
    bool enable_punctuation = true;
    bool enable_diarization = false;
    int32_t max_speakers = 0;
    bool enable_timestamps = true;
    int32_t sample_rate = RAC_STT_DEFAULT_SAMPLE_RATE;
    rac_audio_format_enum_t audio_format = RAC_AUDIO_FORMAT_PCM;
    bool accepts_raw_pcm_s16le = true;
    std::shared_ptr<StreamOperationState> operation_state;
    rac_handle_t backend_stream_handle = nullptr;
    bool backend_stream_unsupported = false;
    std::string request_id;
    bool first_chunk = false;
    {
        std::lock_guard<std::mutex> lock(g_mu());
        auto it = g_sessions().find(session_id);
        if (it == g_sessions().end())
            return RAC_ERROR_INVALID_ARGUMENT;
        if (it->second.is_cancelled.load(std::memory_order_relaxed)) {
            return RAC_ERROR_INVALID_ARGUMENT;
        }
        component_handle = it->second.handle;
        language_buffer = it->second.language;
        detect_language = it->second.detect_language;
        enable_punctuation = it->second.enable_punctuation;
        enable_diarization = it->second.enable_diarization;
        max_speakers = it->second.max_speakers;
        enable_timestamps = it->second.enable_timestamps;
        sample_rate = it->second.sample_rate;
        audio_format = it->second.audio_format;
        accepts_raw_pcm_s16le = it->second.accepts_raw_pcm_s16le;
        operation_state = it->second.operations;
        request_id = it->second.request_id;
    }
    if (component_handle == nullptr) {
        return RAC_ERROR_INVALID_HANDLE;
    }
    if (audio_size == 0) {
        return RAC_SUCCESS;
    }
    if (!accepts_raw_pcm_s16le) {
        rac::stt::dispatch_stt_stream_event(
            component_handle, runanywhere::v1::STT_STREAM_EVENT_KIND_ERROR,
            /*partial=*/nullptr, /*final_output=*/nullptr,
            "STT stream ingestion requires signed 16-bit little-endian PCM audio",
            RAC_ERROR_AUDIO_FORMAT_NOT_SUPPORTED, session_id);
        return RAC_ERROR_AUDIO_FORMAT_NOT_SUPPORTED;
    }
    if (audio_size % sizeof(int16_t) != 0) {
        rac::stt::dispatch_stt_stream_event(
            component_handle, runanywhere::v1::STT_STREAM_EVENT_KIND_ERROR,
            /*partial=*/nullptr, /*final_output=*/nullptr,
            "STT signed 16-bit PCM input must contain whole samples", RAC_ERROR_INVALID_ARGUMENT,
            session_id);
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    // Own one feed operation before accounting, event emission, provider
    // creation/feed, and fallback mutation. stop/cancel closes this gate before
    // waiting, so a provider handle cannot be destroyed between the snapshot
    // above and its eventual use below.
    {
        std::lock_guard<std::mutex> operation_lock(operation_state->mutex);
        if (operation_state->termination != SessionTermination::kActive) {
            return RAC_ERROR_INVALID_ARGUMENT;
        }
        ++operation_state->in_flight_feeds;
        backend_stream_handle = operation_state->backend_stream_handle;
        backend_stream_unsupported = operation_state->backend_stream_unsupported;
    }
    FeedOperationGuard feed_guard(session_id, operation_state);
    {
        std::lock_guard<std::mutex> lock(g_mu());
        auto it = g_sessions().find(session_id);
        if (it == g_sessions().end() || it->second.operations.get() != operation_state.get()) {
            return RAC_ERROR_INVALID_ARGUMENT;
        }
        // Aggregate for the one summary telemetry row emitted at stop.
        first_chunk = (it->second.chunks_fed == 0);
        it->second.chunks_fed += 1;
        it->second.audio_bytes += audio_size;
    }

    // Session-level started — pairs with the one STT_COMPLETED summary emitted
    // at stop so the dashboard sees a started/completed pair per stream
    // session (per-chunk events are PUBLIC-only).
    if (first_chunk) {
        runanywhere::v1::VoiceLifecycleEvent voice;
        voice.set_kind(runanywhere::v1::VOICE_EVENT_KIND_TRANSCRIPTION_STARTED);
        if (component_handle) {
            if (const char* model_id = rac_stt_component_get_model_id(component_handle)) {
                voice.set_model_id(model_id);
            }
        }
        voice.set_is_streaming(true);
        if (!language_buffer.empty()) {
            voice.set_language(language_buffer);
        }
        if (sample_rate > 0) {
            voice.set_sample_rate(sample_rate);
        }
        rac::events::publish_with_session(runanywhere::v1::SDK_COMPONENT_STT,
                                          runanywhere::v1::EVENT_CATEGORY_STT, std::move(voice),
                                          request_id.c_str());
    }

    // Build per-call options. The language buffer lives in language_buffer
    // local until the transcribe call returns.
    rac_stt_options_t options = RAC_STT_OPTIONS_DEFAULT;
    options.language = language_buffer.empty() ? nullptr : language_buffer.c_str();
    options.detect_language = detect_language ? RAC_TRUE : RAC_FALSE;
    options.enable_punctuation = enable_punctuation ? RAC_TRUE : RAC_FALSE;
    options.enable_diarization = enable_diarization ? RAC_TRUE : RAC_FALSE;
    options.max_speakers = max_speakers;
    options.enable_timestamps = enable_timestamps ? RAC_TRUE : RAC_FALSE;
    options.sample_rate = sample_rate;
    options.audio_format = audio_format;

    // Try the persistent-handle path first. Backends that advertise
    // stream_create + stream_feed_audio_chunk keep their recognizer state
    // alive for the whole session. On first chunk we lazily spin up the
    // backend stream; subsequent chunks reuse the handle until the session
    // is stopped or cancelled.
    if (!backend_stream_unsupported) {
        if (backend_stream_handle == nullptr) {
            rac_handle_t new_stream = nullptr;
            rac_result_t create_rc =
                rac_stt_component_stream_create(component_handle, &options, &new_stream);
            if (create_rc == RAC_SUCCESS && new_stream != nullptr) {
                rac_handle_t redundant_stream = nullptr;
                bool cancelled = false;
                {
                    std::lock_guard<std::mutex> operation_lock(operation_state->mutex);
                    cancelled = operation_state->termination == SessionTermination::kCancel;
                    if (cancelled) {
                        redundant_stream = new_stream;
                    } else if (operation_state->backend_stream_handle != nullptr) {
                        // Another concurrent feed may have raced us; keep the
                        // first-in-wins handle and destroy ours if so.
                        redundant_stream = new_stream;
                        backend_stream_handle = operation_state->backend_stream_handle;
                    } else {
                        operation_state->backend_stream_handle = new_stream;
                        backend_stream_handle = new_stream;
                    }
                }
                if (redundant_stream != nullptr) {
                    (void)rac_stt_component_stream_destroy(component_handle, redundant_stream);
                }
                if (cancelled) {
                    return RAC_ERROR_INVALID_ARGUMENT;
                }
            } else if (create_rc == RAC_ERROR_NOT_SUPPORTED) {
                // Backend didn't wire the new slot — remember so subsequent
                // chunks skip the create probe and take the legacy path
                // straight away.
                std::lock_guard<std::mutex> operation_lock(operation_state->mutex);
                if (operation_state->termination == SessionTermination::kCancel) {
                    return RAC_ERROR_INVALID_ARGUMENT;
                }
                operation_state->backend_stream_unsupported = true;
                backend_stream_unsupported = true;
            } else {
                rac::stt::dispatch_stt_stream_event(
                    component_handle, runanywhere::v1::STT_STREAM_EVENT_KIND_ERROR,
                    /*partial=*/nullptr, /*final_output=*/nullptr, "STT streaming start failed",
                    create_rc, session_id);
                return create_rc;
            }
        }

        if (backend_stream_handle != nullptr) {
            // audio_size is in bytes; convert to Int16 sample count. We
            // assume Int16 PCM mono — matches rac_audio_format_enum_t /
            // RAC_AUDIO_FORMAT_PCM which every current STT backend expects.
            const size_t count = audio_size / sizeof(int16_t);
            std::vector<int16_t> aligned_samples(count);
            std::memcpy(aligned_samples.data(), audio_bytes, audio_size);

            StreamBridgeContext context{.handle = component_handle,
                                        .language = options.language ? options.language : "",
                                        .session_id = session_id};

            rac_result_t feed_rc = rac_stt_component_stream_feed_audio_chunk(
                component_handle, backend_stream_handle, aligned_samples.data(), count,
                dispatch_stream_result, &context);
            if (feed_rc != RAC_SUCCESS) {
                rac::stt::dispatch_stt_stream_event(
                    component_handle, runanywhere::v1::STT_STREAM_EVENT_KIND_ERROR,
                    /*partial=*/nullptr, /*final_output=*/nullptr, "STT streaming chunk failed",
                    feed_rc, session_id);
            }
            return feed_rc;
        }
    }

    // One-shot fallback: buffer cheap 100 ms feeds in commons and invoke the
    // expensive recognizer only after speech + trailing silence closes an
    // utterance. This keeps unsupported QHexRT/Whisper sessions genuinely
    // usable as Live STT without per-frame inference or queue growth.
    std::string utterance;
    {
        std::lock_guard<std::mutex> lock(g_mu());
        auto it = g_sessions().find(session_id);
        if (it == g_sessions().end() || it->second.operations.get() != operation_state.get()) {
            return RAC_ERROR_INVALID_ARGUMENT;
        }
        if (!feed_fallback_utterance(it->second, audio_bytes, audio_size, false, &utterance)) {
            return RAC_SUCCESS;
        }
    }
    return transcribe_fallback_utterance(component_handle, session_id, utterance, options);
#endif
}

rac_result_t rac_stt_stream_stop_proto(uint64_t session_id) {
    if (session_id == 0)
        return RAC_ERROR_INVALID_ARGUMENT;
#if defined(RAC_HAVE_PROTOBUF)
    return terminate_stream_session(session_id, SessionTermination::kStop);
#else
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#endif
}

rac_result_t rac_stt_stream_cancel_proto(uint64_t session_id) {
    if (session_id == 0)
        return RAC_ERROR_INVALID_ARGUMENT;
#if defined(RAC_HAVE_PROTOBUF)
    return terminate_stream_session(session_id, SessionTermination::kCancel);
#else
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#endif
}

}  // extern "C"

#if defined(RAC_HAVE_PROTOBUF)
namespace rac::stt {

/**
 * @brief Internal helper invoked by stt_component.cpp's streaming
 *        dispatcher per partial/final result. Serializes one
 *        STTStreamEvent and fires the registered callback.
 *
 * Available only when Protobuf is linked. Non-Protobuf builds expose the
 * backend-facing text callback directly and do not emit SDK proto events.
 *
 * Looks up the most recent active session bound to @p handle (if any) and
 * stamps its request_id on the emitted event so downstream consumers can
 * correlate partials and finals.
 */
void dispatch_stt_stream_event(rac_handle_t handle, runanywhere::v1::STTStreamEventKind kind,
                               const runanywhere::v1::STTPartialResult* partial,
                               const runanywhere::v1::STTOutput* final_output,
                               const char* error_message, int error_code, uint64_t session_id) {
    // Hold the InFlightGuard across the whole
    // dispatch so rac_stt_proto_quiesce() can spin-wait on the counter
    // before destroy threads free user_data.
    rac::stream::InFlightGuard in_flight_guard(g_in_flight);
    rac::stream::CallbackSlot<rac_stt_stream_proto_callback_fn> slot;
    uint64_t seq = 0;
    std::string request_id;
    uint64_t correlated_session_id = session_id;
    std::shared_ptr<StreamOperationState> operation_state;
    {
        std::lock_guard<std::mutex> lock(g_mu());
        auto it = g_slots().find(handle);
        if (it == g_slots().end() || it->second.fn == nullptr)
            return;
        // Prefer the caller-supplied session_id when known so events stay
        // bound to the producing session even with multiple concurrent
        // sessions on the same component handle. Fall back to the legacy
        // first-active-session-by-handle scan only when no session_id was
        // threaded through (e.g. legacy callbacks emitting handle-only).
        if (session_id != 0) {
            auto sit = g_sessions().find(session_id);
            if (sit == g_sessions().end() || sit->second.handle != handle) {
                // Never relabel a late explicit-session event onto another
                // session sharing the same component handle.
                return;
            }
            request_id = sit->second.request_id;
            operation_state = sit->second.operations;
        }
        if (session_id == 0) {
            for (const auto& [candidate_id, session] : g_sessions()) {
                if (session.handle == handle &&
                    !session.is_cancelled.load(std::memory_order_relaxed)) {
                    request_id = session.request_id;
                    correlated_session_id = candidate_id;
                    operation_state = session.operations;
                    break;
                }
            }
        }
        if (operation_state) {
            std::lock_guard<std::mutex> operation_lock(operation_state->mutex);
            const bool draining_accepted_feed =
                operation_state->termination == SessionTermination::kStop &&
                operation_state->in_flight_feeds > 0;
            const bool draining_stop_flush =
                operation_state->termination == SessionTermination::kStop &&
                g_draining_stop_session_id == correlated_session_id;
            if (operation_state->drop_events || operation_state->cleanup_finished ||
                (operation_state->termination != SessionTermination::kActive &&
                 !draining_accepted_feed && !draining_stop_flush)) {
                return;
            }
            ++operation_state->in_flight_dispatches;
        }
        slot = it->second;
        seq = ++(it->second.seq);
    }
    DispatchOperationGuard dispatch_guard(correlated_session_id, operation_state);

    thread_local runanywhere::v1::STTStreamEvent proto_event;
    thread_local std::vector<uint8_t> scratch;

    proto_event.Clear();
    proto_event.set_seq(seq);
    proto_event.set_timestamp_us(now_us());
    if (!request_id.empty()) {
        proto_event.set_request_id(request_id);
    }
    proto_event.set_kind(kind);
    if (partial) {
        *proto_event.mutable_partial() = *partial;
    }
    if (final_output) {
        *proto_event.mutable_final_output() = *final_output;
    }
    if (error_code != 0 || (error_message && error_message[0] != '\0')) {
        rac::foundation::populate_sdk_error(proto_event.mutable_error(),
                                            error_code != 0 ? static_cast<rac_result_t>(error_code)
                                                            : RAC_ERROR_UNKNOWN);
        if (error_message && error_message[0] != '\0') {
            proto_event.mutable_error()->set_message(error_message);
        }
    }

    const size_t needed = static_cast<size_t>(proto_event.ByteSizeLong());
    if (scratch.size() < needed)
        scratch.resize(needed);
    if (!proto_event.SerializeToArray(scratch.data(), static_cast<int>(needed))) {
        RAC_LOG_WARNING("stt", "dispatch_stt_stream_event: SerializeToArray failed");
        return;
    }
    DispatchSessionScope dispatch_scope(correlated_session_id);
    DispatchDepthScope dispatch_depth_scope;
    slot.fn(scratch.data(), needed, slot.user_data);
}

}  // namespace rac::stt
#endif  // RAC_HAVE_PROTOBUF
