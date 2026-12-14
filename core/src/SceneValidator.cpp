#include "pluginrack/SceneValidator.h"
#include "pluginrack/MultibandEffect.h"
#include "pluginrack/DeEsserEffect.h"
#include "pluginrack/DelayEffect.h"
#include "pluginrack/LimiterEffect.h"
#include "pluginrack/ReverbEffect.h"
#include "pluginrack/SaturationEffect.h"
#include "pluginrack/SceneLimits.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pluginrack {

namespace {

constexpr std::size_t kMaxPlaybackPathChars = 4096;
constexpr float kMinGainDb = -60.0f;
constexpr float kMaxGainDb = 12.0f;
constexpr float kMinTrimDb = -12.0f;
constexpr float kMaxTrimDb = 12.0f;
constexpr float kMinPan = -1.0f;
constexpr float kMaxPan = 1.0f;
constexpr float kMinEqFreqHz = 10.0f;
constexpr float kMaxEqFreqHz = 22050.0f;
constexpr float kMinEqGainDb = -15.0f;
constexpr float kMaxEqGainDb = 15.0f;
constexpr float kMinEqQ = 0.1f;
constexpr float kMaxEqQ = 20.0f;
constexpr float kMinEqDelayMs = 0.0f;
constexpr float kMaxEqDelayMs = 1000.0f;
constexpr std::size_t kMaxEqBands = 7;
constexpr std::size_t kMaxEffects = 4;
// VST inserts are deliberately unbounded per strip; the engine owns the real
// cap so a scene validator can never disagree with a live strip about how
// many inserts it holds.
// A chain row is one insert or one built-in effect, so the row ceiling must
// leave room for every insert the engine allows plus the built-ins.
constexpr std::size_t kMaxInserts = 64;
constexpr std::size_t kMaxChainItems = kMaxInserts + 16;
constexpr std::size_t kMaxWatchedDevices = 64;
// Buffer sizes the device layer negotiates; anything outside this is a sign of
// a hand-edited or foreign file, not a real session. 32 is the lowest block an
// ASIO interface offers (M-Audio M-Track), so a session can legitimately save
// and restore at that size.
constexpr int kMinBufferFrames = 32;
// A device pair offset must name two real channels, so it is even and
// non-negative. The ceiling only rejects impossible files: the device may
// open narrower than the save (fewer physical channels), and the runtime
// falls back to 1/2 there instead of going silent. 62 covers pairs up to
// 63/64 on large multichannel interfaces.
constexpr int kMaxOutputFirstChannel = 62;
constexpr int kMaxBufferFrames = 8192;
constexpr float kMinDynamicsMakeupDb = -24.0f;
constexpr float kMaxDynamicsMakeupDb = 24.0f;
constexpr float kMinDynamicsInputGainDb = -24.0f;
constexpr float kMaxDynamicsInputGainDb = 24.0f;
constexpr float kMinDynamicsKneeDb = 0.0f;
constexpr float kMaxDynamicsKneeDb = 24.0f;
// The ranges the editor's dynamics knobs expose, so every scene this build
// writes passes and anything else is flagged.
constexpr float kMinDynamicsThresholdDb = -60.0f;
constexpr float kMaxDynamicsThresholdDb = 0.0f;
constexpr float kMaxDynamicsRatio = 80.0f;
constexpr float kMaxDynamicsAttackMs = 200.0f;
constexpr float kMaxDynamicsReleaseMs = 1000.0f;
// EQWindow's RTA display controls.
constexpr float kMinEqRtaOffsetDb = -60.0f;
constexpr float kMaxEqRtaOffsetDb = 60.0f;
constexpr int kMaxEqRtaWeighting = 2;

bool isSupportedSampleRate(double sampleRate) {
    return sampleRate == 44100.0 || sampleRate == 48000.0 || sampleRate == 88200.0 ||
           sampleRate == 96000.0;
}

void validateEffects(const char* kind, std::uint32_t id,
                     const std::vector<DynamicsEffect>& effects,
                     std::vector<SceneError>& errors) {
    if (effects.size() > kMaxEffects) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                          std::string(kind) + " " + std::to_string(id) +
                              " effects has more than 4 slots"});
    }
    std::unordered_set<std::uint32_t> effectIds;
    effectIds.reserve(effects.size() * 2 + 1);
    for (const auto& effect : effects) {
        // Name the field that failed: one generic message left a user with a
        // 10-parameter editor no clue which knob the scene rejected.
        const std::string where = std::string(kind) + " " + std::to_string(id) +
                                  " dynamics effect " + std::to_string(effect.id);
        const auto flag = [&](const char* field, const char* range) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              where + " " + field + " out of range " + range});
        };
        if (effect.id == 0) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " dynamics effect id must not be zero"});
        }
        if (!std::isfinite(effect.thresholdDb) ||
            effect.thresholdDb < kMinDynamicsThresholdDb ||
            effect.thresholdDb > kMaxDynamicsThresholdDb) {
            flag("thresholdDb", "[-60, 0]");
        }
        if (!std::isfinite(effect.ratio) || effect.ratio < 1.0f ||
            effect.ratio > kMaxDynamicsRatio) {
            flag("ratio", "[1, 80]");
        }
        if (!std::isfinite(effect.attackMs) || effect.attackMs <= 0.0f ||
            effect.attackMs > kMaxDynamicsAttackMs) {
            flag("attackMs", "(0, 200]");
        }
        if (!std::isfinite(effect.releaseMs) || effect.releaseMs <= 0.0f ||
            effect.releaseMs > kMaxDynamicsReleaseMs) {
            flag("releaseMs", "(0, 1000]");
        }
        if (!std::isfinite(effect.makeupDb) ||
            effect.makeupDb < kMinDynamicsMakeupDb ||
            effect.makeupDb > kMaxDynamicsMakeupDb) {
            flag("makeupDb", "[-24, 24]");
        }
        if (!std::isfinite(effect.inputGainDb) ||
            effect.inputGainDb < kMinDynamicsInputGainDb ||
            effect.inputGainDb > kMaxDynamicsInputGainDb) {
            flag("inputGainDb", "[-24, 24]");
        }
        if (!std::isfinite(effect.kneeDb) || effect.kneeDb < kMinDynamicsKneeDb ||
            effect.kneeDb > kMaxDynamicsKneeDb) {
            flag("kneeDb", "[0, 24]");
        }
        if (!std::isfinite(effect.holdMs) || effect.holdMs < kDynamicsMinHoldMs ||
            effect.holdMs > kDynamicsMaxHoldMs) {
            flag("holdMs", "[0, 2000]");
        }
        if (!std::isfinite(effect.hysteresisDb) ||
            effect.hysteresisDb < kDynamicsMinHysteresisDb ||
            effect.hysteresisDb > kDynamicsMaxHysteresisDb) {
            flag("hysteresisDb", "[0, 24]");
        }
        if (!std::isfinite(effect.sidechainHz) ||
            effect.sidechainHz < kDynamicsMinSidechainHz ||
            effect.sidechainHz > kDynamicsMaxSidechainHz) {
            flag("sidechainHz", "[0, 1000]");
        }
        if (!std::isfinite(effect.mixPercent) ||
            effect.mixPercent < kDynamicsMinMixPercent ||
            effect.mixPercent > kDynamicsMaxMixPercent) {
            flag("mixPercent", "[0, 100]");
        }
        // The chain refers to effects by id, so a duplicate makes the lookup
        // ambiguous and the strip would run the wrong row.
        if (effect.id != 0 && !effectIds.insert(effect.id).second) {
            errors.push_back({SceneErrorCode::DuplicateEffectId, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " has duplicate effect id " + std::to_string(effect.id)});
        }
    }
}

void validateMultiband(const char* kind, std::uint32_t id, const std::vector<MultibandEffect>& effects, std::vector<SceneError>& errors) {
    if (effects.size() > 3) errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " multibandEffects too many"});
    for (const auto& e : effects) {
        if (e.bands.empty() || e.bands.size() > 6) errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " multiband band count out of range [1,6]"});
        if (!std::isfinite(e.inputGainDb) || e.inputGainDb < kMinDynamicsMakeupDb || e.inputGainDb > kMaxDynamicsMakeupDb)
            errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " multiband inputGainDb out of range [-24, 24]"});
        if (!std::isfinite(e.outputGainDb) || e.outputGainDb < kMinDynamicsMakeupDb || e.outputGainDb > kMaxDynamicsMakeupDb)
            errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " multiband outputGainDb out of range [-24, 24]"});
        if (!std::isfinite(e.mixPercent) || e.mixPercent < kDynamicsMinMixPercent || e.mixPercent > kDynamicsMaxMixPercent)
            errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " multiband mixPercent out of range [0, 100]"});
        if (!std::isfinite(e.lookaheadMs) || e.lookaheadMs < kMultibandMinLookaheadMs || e.lookaheadMs > kMultibandMaxLookaheadMs)
            errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " multiband lookaheadMs out of range [0, 5]"});
        for (const auto& b : e.bands) {
            if (!std::isfinite(b.freqHz) || b.freqHz < kMultibandMinFreqHz || b.freqHz > kMultibandMaxFreqHz ||
                !std::isfinite(b.q) || b.q < kMultibandMinQ || b.q > kMultibandMaxQ ||
                !std::isfinite(b.thresholdDb) || b.thresholdDb < -60.0f || b.thresholdDb > 0.0f ||
                !std::isfinite(b.rangeDb) || b.rangeDb < kMultibandMinRangeDb || b.rangeDb > kMultibandMaxRangeDb ||
                !std::isfinite(b.attackMs) || b.attackMs <= 0.0f || b.attackMs > 200.0f ||
                !std::isfinite(b.releaseMs) || b.releaseMs <= 0.0f || b.releaseMs > 1000.0f ||
                !std::isfinite(b.holdMs) || b.holdMs < kMultibandMinHoldMs || b.holdMs > kMultibandMaxHoldMs ||
                !std::isfinite(b.makeupDb) || b.makeupDb < kMinDynamicsMakeupDb || b.makeupDb > kMaxDynamicsMakeupDb ||
                !std::isfinite(b.kneeDb) || b.kneeDb < kMinDynamicsKneeDb || b.kneeDb > kMaxDynamicsKneeDb)
                errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " invalid multiband band parameters"});
        }
    }
}
void validateDeEssers(const char* kind, std::uint32_t id, const std::vector<DeEsserEffect>& effects, std::vector<SceneError>& errors) {
    if (effects.size() > 3) errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " deEsserEffects too many"});
    for (const auto& e : effects) {
        if (!std::isfinite(e.freqHz) || e.freqHz < 100.0f || e.freqHz > 16000.0f || !std::isfinite(e.q) || e.q < 0.1f || e.q > 20.0f || !std::isfinite(e.thresholdDb) || e.thresholdDb < -60.0f || e.thresholdDb > 0.0f || !std::isfinite(e.rangeDb) || e.rangeDb < 0.0f || e.rangeDb > 36.0f ||
            !std::isfinite(e.attackMs) || e.attackMs <= 0.0f || e.attackMs > kMaxDynamicsAttackMs ||
            !std::isfinite(e.releaseMs) || e.releaseMs <= 0.0f || e.releaseMs > kMaxDynamicsReleaseMs) errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " invalid deesser parameters"});
    }
}
void validateLimiters(const char* kind, std::uint32_t id, const std::vector<LimiterEffect>& effects, std::vector<SceneError>& errors) {
    if (effects.size() > 3) errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " limiterEffects too many"});
    for (const auto& e : effects) {
        if (!std::isfinite(e.inputGainDb) || e.inputGainDb < -48.0f || e.inputGainDb > 48.0f || !std::isfinite(e.ceilingDb) || e.ceilingDb < -12.0f || e.ceilingDb > 0.0f || !std::isfinite(e.lookaheadMs) || e.lookaheadMs < 0.0f || e.lookaheadMs > 10.0f || !std::isfinite(e.releaseMs) || e.releaseMs < 1.0f || e.releaseMs > 2000.0f) errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " invalid limiter parameters"});
    }
}
void validateGenerators(const char* kind, std::uint32_t id, const std::vector<GeneratorEffect>& effects, std::vector<SceneError>& errors) {
    if (effects.size() > 3) errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " generatorEffects too many"});
    for (const auto& e : effects) {
        if (!isGeneratorEffectValid(e)) errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " invalid generator parameters"});
    }
}
void validateDelays(const char* kind, std::uint32_t id, const std::vector<DelayEffect>& effects, std::vector<SceneError>& errors) {
    if (effects.size() > 3) errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " delayEffects too many"});
    for (const auto& e : effects) {
        if (!std::isfinite(e.timeMs) || e.timeMs < kDelayMinTimeMs || e.timeMs > kDelayMaxTimeMs
            || !std::isfinite(e.feedback) || e.feedback < 0.0f || e.feedback > kDelayMaxFeedback
            || !std::isfinite(e.lowCutHz) || e.lowCutHz < kDelayMinLowCutHz || e.lowCutHz > kDelayMaxLowCutHz
            || !std::isfinite(e.highCutHz) || e.highCutHz < kDelayMinHighCutHz || e.highCutHz > kDelayMaxHighCutHz
            || !std::isfinite(e.mix) || e.mix < 0.0f || e.mix > 1.0f) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " invalid delay parameters"});
        }
    }
}
void validateReverbs(const char* kind, std::uint32_t id, const std::vector<ReverbEffect>& effects, std::vector<SceneError>& errors) {
    if (effects.size() > 3) errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " reverbEffects too many"});
    for (const auto& e : effects) {
        if (!std::isfinite(e.size) || e.size < 0.0f || e.size > 1.0f
            || !std::isfinite(e.damping) || e.damping < 0.0f || e.damping > 1.0f
            || !std::isfinite(e.preDelayMs) || e.preDelayMs < 0.0f || e.preDelayMs > kReverbMaxPreDelayMs
            || !std::isfinite(e.width) || e.width < 0.0f || e.width > 1.0f
            || !std::isfinite(e.mix) || e.mix < 0.0f || e.mix > 1.0f) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " invalid reverb parameters"});
        }
    }
}
void validateSaturations(const char* kind, std::uint32_t id, const std::vector<SaturationEffect>& effects, std::vector<SceneError>& errors) {
    if (effects.size() > 3) errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " saturationEffects too many"});
    for (const auto& e : effects) {
        const bool curveOk = e.curve == SaturationCurve::SoftClip || e.curve == SaturationCurve::Tube || e.curve == SaturationCurve::Tape;
        if (!curveOk
            || !std::isfinite(e.driveDb) || e.driveDb < kSaturationMinDriveDb || e.driveDb > kSaturationMaxDriveDb
            || !std::isfinite(e.tone) || e.tone < -1.0f || e.tone > 1.0f
            || !std::isfinite(e.mix) || e.mix < 0.0f || e.mix > 1.0f
            || !std::isfinite(e.outputDb) || e.outputDb < kSaturationMinOutputDb || e.outputDb > kSaturationMaxOutputDb
            || (e.oversampling != 1 && e.oversampling != 2 && e.oversampling != 4)) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " invalid saturation parameters"});
        }
    }
}
void validateFeedbackSuppressors(const char* kind, std::uint32_t id, const std::vector<FeedbackSuppressorEffect>& effects, std::vector<SceneError>& errors) {
    if (effects.size() > 3) errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " feedbackSuppressorEffects too many"});
    for (const auto& e : effects) {
        if (!std::isfinite(e.strength) || e.strength < 0.0f || e.strength > 1.0f
            || !std::isfinite(e.attenuationDb)
            || e.attenuationDb < kFeedbackSuppressorMinAttenuationDb
            || e.attenuationDb > kFeedbackSuppressorMaxAttenuationDb
            || !std::isfinite(e.gainReductionMultiplier)
            || e.gainReductionMultiplier < kFeedbackSuppressorMinGainReductionMultiplier
            || e.gainReductionMultiplier > kFeedbackSuppressorMaxGainReductionMultiplier
            || !std::isfinite(e.attackMs)
            || e.attackMs < kFeedbackSuppressorMinAttackMs
            || e.attackMs > kFeedbackSuppressorMaxAttackMs
            || !std::isfinite(e.holdMs)
            || e.holdMs < kFeedbackSuppressorMinHoldMs
            || e.holdMs > kFeedbackSuppressorMaxHoldMs
            || !std::isfinite(e.releaseMs)
            || e.releaseMs < kFeedbackSuppressorMinReleaseMs
            || e.releaseMs > kFeedbackSuppressorMaxReleaseMs
            || !std::isfinite(e.detectionDelayMs)
            || e.detectionDelayMs < kFeedbackSuppressorMinDetectionDelayMs
            || e.detectionDelayMs > kFeedbackSuppressorMaxDetectionDelayMs
            || !std::isfinite(e.inputSensitivityDb)
            || e.inputSensitivityDb < kFeedbackSuppressorMinSensitivityDb
            || e.inputSensitivityDb > kFeedbackSuppressorMaxSensitivityDb
            || !std::isfinite(e.detectorHighPassHz)
            || e.detectorHighPassHz < kFeedbackSuppressorMinDetectorHz
            || e.detectorHighPassHz > kFeedbackSuppressorMaxHighPassHz
            || !std::isfinite(e.detectorLowPassHz)
            || e.detectorLowPassHz < kFeedbackSuppressorMinLowPassHz
            || e.detectorLowPassHz > kFeedbackSuppressorMaxDetectorHz
            || e.detectorLowPassHz - e.detectorHighPassHz < kFeedbackSuppressorDetectorGapHz) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " invalid feedback suppressor parameters"});
        }
    }
}

void validateSpectralDenoisers(const char* kind, std::uint32_t id,
                               const std::vector<SpectralDenoiserEffect>& effects,
                               std::vector<SceneError>& errors) {
    if (effects.size() > 3) errors.push_back({SceneErrorCode::ValueOutOfRange, id, std::string(kind) + " spectralDenoiserEffects too many"});
    std::unordered_set<std::uint32_t> effectIds;
    effectIds.reserve(effects.size() * 2 + 1);
    for (const auto& e : effects) {
        if (e.id == 0) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " spectral denoiser id must not be zero"});
        } else if (!effectIds.insert(e.id).second) {
            errors.push_back({SceneErrorCode::DuplicateEffectId, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " has duplicate spectral denoiser id " + std::to_string(e.id)});
        }
        if (e.mode != SpectralDenoiserMode::Learn && e.mode != SpectralDenoiserMode::Adaptive) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " has an unknown spectral denoiser mode"});
        }
        if (!isSpectralDenoiserFftSizeSupported(e.fftSize)) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " spectral denoiser fftSize out of range [512, 1024, 2048, 4096]"});
        }
        if (!std::isfinite(e.reductionDb) || e.reductionDb < kSpectralDenoiserMinReductionDb ||
            e.reductionDb > kSpectralDenoiserMaxReductionDb) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " spectral denoiser reductionDb out of range [0, 40]"});
        }
        if (!e.profileTrimDb.empty()
            && e.profileTrimDb.size()
                != static_cast<std::size_t>(kSpectralDenoiserTrimBandCount)) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " spectral denoiser profile trim must have 32 bands"});
        } else {
            for (float trim : e.profileTrimDb) {
                if (!std::isfinite(trim) || trim < kSpectralDenoiserMinTrimDb
                    || trim > kSpectralDenoiserMaxTrimDb) {
                    errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                                      std::string(kind) + " " + std::to_string(id) +
                                          " spectral denoiser profile trim out of range"});
                    break;
                }
            }
        }
        if (!std::isfinite(e.thresholdOffsetDb)
            || e.thresholdOffsetDb < kSpectralDenoiserMinThresholdOffsetDb
            || e.thresholdOffsetDb > kSpectralDenoiserMaxThresholdOffsetDb) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " spectral denoiser threshold offset out of range"});
        }
        if (!std::isfinite(e.mixPercent) || e.mixPercent < kSpectralDenoiserMinMixPercent
            || e.mixPercent > kSpectralDenoiserMaxMixPercent) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " spectral denoiser mix out of range [0, 100]"});
        }
        if (!std::isfinite(e.speed) || e.speed < kSpectralDenoiserMinSpeed
            || e.speed > kSpectralDenoiserMaxSpeed) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " spectral denoiser speed out of range [0.25, 4]"});
        }
        if (!std::isfinite(e.learnSeconds) || e.learnSeconds < kSpectralDenoiserMinLearnSeconds
            || e.learnSeconds > kSpectralDenoiserMaxLearnSeconds) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " spectral denoiser learn length out of range [0.5, 3]"});
        }
        if (!std::isfinite(e.stereoLinkPercent)
            || e.stereoLinkPercent < kSpectralDenoiserMinStereoLinkPercent
            || e.stereoLinkPercent > kSpectralDenoiserMaxStereoLinkPercent) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " spectral denoiser stereo link out of range [0, 100]"});
        }
        const bool hasProfile = !e.noiseProfile.empty() || e.profileSampleRate > 0.0;
        if (!hasProfile) {
            continue;
        }
        if (!isSpectralDenoiserProfileSize(e.noiseProfile.size()) ||
            !std::isfinite(e.profileSampleRate) || e.profileSampleRate <= 0.0) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " spectral denoiser profile is incomplete"});
            continue;
        }
        for (float bin : e.noiseProfile) {
            if (!std::isfinite(bin) || bin < 0.0f) {
                errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                                  std::string(kind) + " " + std::to_string(id) +
                                      " spectral denoiser profile has an invalid bin"});
                break;
            }
        }
    }
}

void validateInserts(const char* kind, std::uint32_t id,
                     const std::vector<InsertSlot>& inserts,
                     std::vector<SceneError>& errors) {
    if (inserts.size() > kMaxInserts) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                          std::string(kind) + " " + std::to_string(id) + " has " +
                              std::to_string(inserts.size()) + " inserts, expected at most " +
                              std::to_string(kMaxInserts)});
    }
    std::unordered_set<std::uint32_t> insertIds;
    insertIds.reserve(inserts.size() * 2 + 1);
    for (const InsertSlot& slot : inserts) {
        if (slot.id == 0) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " insert slot id must not be zero"});
        } else if (!insertIds.insert(slot.id).second) {
            errors.push_back({SceneErrorCode::DuplicateInsertId, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " has duplicate insert id " + std::to_string(slot.id)});
        }
        // The host refuses to load a larger blob. Refusing it here keeps the
        // save from succeeding and the next open from losing the plugin.
        if (slot.pluginState.size() >
            static_cast<std::size_t>(kMaxPluginStateBase64Chars)) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              std::string(kind) + " " + std::to_string(id) + " insert " +
                                  std::to_string(slot.id) + " (" +
                                  (slot.pluginName.empty() ? "plugin" : slot.pluginName) +
                                  ") state is too large to load"});
        }
    }
}

// Every chain row must point at a row the strip actually holds. Insert rows are
// maintained atomically with the inserts themselves, so a dangling one is a
// corrupt file; the render path would skip it silently and the scene would open
// looking healthy while that row never runs.
void validateChain(const char* kind, std::uint32_t id, const std::vector<ChainItem>& chain,
                   const std::vector<InsertSlot>& inserts, std::vector<SceneError>& errors) {
    if (chain.size() > kMaxChainItems) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                          std::string(kind) + " " + std::to_string(id) + " chain has " +
                              std::to_string(chain.size()) + " items, expected at most " +
                              std::to_string(kMaxChainItems)});
    }
    std::unordered_set<std::uint32_t> insertIds;
    for (const InsertSlot& slot : inserts) insertIds.insert(slot.id);

    std::unordered_set<std::uint64_t> seen;
    seen.reserve(chain.size() * 2 + 1);
    for (const ChainItem& item : chain) {
        const std::uint64_t key =
            (static_cast<std::uint64_t>(static_cast<int>(item.type)) << 32) | item.id;
        if (!seen.insert(key).second) {
            errors.push_back({SceneErrorCode::DuplicateChainItem, id,
                              std::string(kind) + " " + std::to_string(id) +
                                  " chain repeats item id " + std::to_string(item.id)});
            continue;
        }
        switch (item.type) {
            case ChainItemType::Eq:
                if (item.id != 0) {
                    errors.push_back({SceneErrorCode::UnknownChainItem, id,
                                      std::string(kind) + " " + std::to_string(id) +
                                          " chain has an Eq item with id " +
                                          std::to_string(item.id) + ", expected 0"});
                }
                break;
            case ChainItemType::Dynamics:
            case ChainItemType::Multiband:
            case ChainItemType::DeEsser:
            case ChainItemType::Limiter:
            case ChainItemType::FeedbackSuppressor:
            case ChainItemType::SpectralDenoiser:
            case ChainItemType::Generator:
            case ChainItemType::Delay:
            case ChainItemType::Reverb:
            case ChainItemType::Saturation:
                // Deliberately not checked against the strip's effects: scenes
                // written by earlier builds carry rows such as a stale
                // `Dynamics 2` next to effects 1 and 3, and the mixer tolerates
                // them (an unresolvable row simply does not run). Rejecting
                // those files would refuse to open real sessions.
                break;
            case ChainItemType::Insert:
                if (!insertIds.contains(item.id)) {
                    errors.push_back({SceneErrorCode::UnknownChainItem, id,
                                      std::string(kind) + " " + std::to_string(id) +
                                          " chain references unknown insert " +
                                          std::to_string(item.id)});
                }
                break;
        }
    }
}

void validateRtaSettings(const char* kind, std::uint32_t id, float offsetDb, int weighting,
                         std::vector<SceneError>& errors) {
    if (!std::isfinite(offsetDb) || offsetDb < kMinEqRtaOffsetDb || offsetDb > kMaxEqRtaOffsetDb) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                          std::string(kind) + " " + std::to_string(id) +
                              " eqRtaOffsetDb out of range [-60, 60]"});
    }
    if (weighting < 0 || weighting > kMaxEqRtaWeighting) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                          std::string(kind) + " " + std::to_string(id) +
                              " eqRtaWeighting must be 0 (Z), 1 (A) or 2 (C)"});
    }
}

void validateEffectRtaSettings(const char* kind,
                               std::uint32_t id,
                               const char* label,
                               float offsetDb,
                               int weighting,
                               std::vector<SceneError>& errors) {
    if (!std::isfinite(offsetDb) || offsetDb < kMinEqRtaOffsetDb || offsetDb > kMaxEqRtaOffsetDb) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                          std::string(kind) + " " + std::to_string(id) + " " +
                              label + "RtaOffsetDb out of range [-60, 60]"});
    }
    if (weighting < 0 || weighting > kMaxEqRtaWeighting) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                          std::string(kind) + " " + std::to_string(id) + " " +
                              label + "RtaWeighting must be 0 (Z), 1 (A) or 2 (C)"});
    }
}

void validateEqBands(const char* kind, std::uint32_t id, const std::vector<EqBand>& bands,
                     std::vector<SceneError>& errors) {
    if (bands.size() > kMaxEqBands) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                          std::string(kind) + " " + std::to_string(id) + " eqBands has " +
                              std::to_string(bands.size()) + " bands, expected at most 7"});
    }
    for (std::size_t i = 0; i < bands.size(); ++i) {
        const EqBand& band = bands[i];
        const std::string where =
            std::string(kind) + " " + std::to_string(id) + " eqBands[" + std::to_string(i) + "]";
        if (!std::isfinite(band.freqHz) || band.freqHz < kMinEqFreqHz ||
            band.freqHz > kMaxEqFreqHz) {
            errors.push_back(
                {SceneErrorCode::ValueOutOfRange, id, where + " freqHz out of range [10, 22050]"});
        }
        if (!std::isfinite(band.gainDb) || band.gainDb < kMinEqGainDb ||
            band.gainDb > kMaxEqGainDb) {
            errors.push_back(
                {SceneErrorCode::ValueOutOfRange, id, where + " gainDb out of range [-15, 15]"});
        }
        if (!std::isfinite(band.q) || band.q < kMinEqQ || band.q > kMaxEqQ) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              where + " q out of range [0.1, 20]"});
        }
        if (band.slopeDbPerOct != 12 && band.slopeDbPerOct != 24 &&
            band.slopeDbPerOct != 48) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                              where + " slopeDbPerOct must be 12, 24 or 48 dB/oct"});
        }
    }
}

void validateEqDelay(const char* kind, std::uint32_t id, float delayMs,
                     std::vector<SceneError>& errors) {
    if (!std::isfinite(delayMs) || delayMs < kMinEqDelayMs || delayMs > kMaxEqDelayMs) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                          std::string(kind) + " " + std::to_string(id) +
                              " eqDelayMs out of range [0, 1000]"});
    }
}

std::string describeMapping(const std::vector<int>& mapping) {
    std::string text = "[";
    for (std::size_t i = 0; i < mapping.size(); ++i) {
        if (i != 0) {
            text += ", ";
        }
        text += std::to_string(mapping[i]);
    }
    text += "]";
    return text;
}

} // namespace

namespace {

// Everything a channel and an output are validated for, once. The caller
// checks the fields only its own kind has.
void validateStrip(const char* kind, const Strip& strip, std::vector<SceneError>& errors) {
    if (!std::isfinite(strip.gainDb) || strip.gainDb < kMinGainDb ||
        strip.gainDb > kMaxGainDb) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, strip.id,
                          std::string(kind) + " " + std::to_string(strip.id) +
                              " gainDb out of range [-60, 12]"});
    }
    validateInserts(kind, strip.id, strip.inserts, errors);
    validateEqBands(kind, strip.id, strip.eqBands, errors);
    validateEqDelay(kind, strip.id, strip.eqDelayMs, errors);
    validateEffects(kind, strip.id, strip.effects, errors);
    validateMultiband(kind, strip.id, strip.multibandEffects, errors);
    validateDeEssers(kind, strip.id, strip.deEsserEffects, errors);
    validateLimiters(kind, strip.id, strip.limiterEffects, errors);
    validateFeedbackSuppressors(kind, strip.id, strip.feedbackSuppressorEffects, errors);
    validateSpectralDenoisers(kind, strip.id, strip.spectralDenoiserEffects, errors);
    validateGenerators(kind, strip.id, strip.generatorEffects, errors);
    validateDelays(kind, strip.id, strip.delayEffects, errors);
    validateReverbs(kind, strip.id, strip.reverbEffects, errors);
    validateSaturations(kind, strip.id, strip.saturationEffects, errors);
    validateChain(kind, strip.id, strip.chain, strip.inserts, errors);
    validateRtaSettings(kind, strip.id, strip.eqRtaOffsetDb, strip.eqRtaWeighting,
                        errors);
    validateEffectRtaSettings(kind, strip.id, "multiband", strip.multibandRtaOffsetDb,
                              strip.multibandRtaWeighting, errors);
    validateEffectRtaSettings(kind, strip.id, "deEsser", strip.deEsserRtaOffsetDb,
                              strip.deEsserRtaWeighting, errors);
    validateEffectRtaSettings(kind, strip.id, "feedbackSuppressor",
                              strip.feedbackSuppressorRtaOffsetDb,
                              strip.feedbackSuppressorRtaWeighting, errors);
}

} // namespace

std::vector<SceneError> validate(const Scene& scene) {
    std::vector<SceneError> errors;

    if (scene.schemaVersion < 1 || scene.schemaVersion > kSchemaVersion) {
        errors.push_back({SceneErrorCode::UnsupportedSchemaVersion, 0,
                          "unsupported schemaVersion " + std::to_string(scene.schemaVersion) +
                              "; expected 1 to " + std::to_string(kSchemaVersion)});
    }
    if (scene.channels.empty()) {
        errors.push_back({SceneErrorCode::NoChannels, 0, "scene has no channels"});
    }
    if (scene.outputs.empty()) {
        errors.push_back({SceneErrorCode::NoOutputs, 0, "scene has no outputs"});
    }
    // Caps keep a hand-edited file from reserving an unbounded number of
    // strips and routes in prepare().
    if (scene.channels.size() > pluginrack::kMaxChannels) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                          "scene has " + std::to_string(scene.channels.size()) +
                              " channels, expected at most 64"});
    }
    if (scene.outputs.size() > pluginrack::kMaxOutputs) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                          "scene has " + std::to_string(scene.outputs.size()) +
                              " outputs, expected at most 32"});
    }
    if (scene.routes.size() > kMaxRoutes) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                          "scene has " + std::to_string(scene.routes.size()) +
                              " routes, expected at most 1024"});
    }
    if (scene.buses.size() > kMaxBuses) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                          "scene has " + std::to_string(scene.buses.size()) +
                              " buses, expected at most 16"});
    }
    if (scene.busSends.size() > kMaxBusSends) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                          "scene has " + std::to_string(scene.busSends.size()) +
                              " bus sends, expected at most 1024"});
    }
    if (scene.busRoutes.size() > kMaxBusRoutes) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                          "scene has " + std::to_string(scene.busRoutes.size()) +
                              " bus routes, expected at most 512"});
    }
    if (scene.busBusSends.size() > kMaxBusBusSends) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                          "scene has " + std::to_string(scene.busBusSends.size()) +
                              " bus-bus sends, expected at most 512"});
    }
    if (scene.bufferFrames < kMinBufferFrames || scene.bufferFrames > kMaxBufferFrames) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                          "bufferFrames " + std::to_string(scene.bufferFrames) +
                              " is not within [32, 8192]"});
    }

    std::unordered_set<std::uint32_t> channelIds;
    channelIds.reserve(scene.channels.size() * 2 + 1);
    std::unordered_map<std::uint32_t, const Channel*> channelById;
    channelById.reserve(scene.channels.size() * 2 + 1);
    for (const Channel& channel : scene.channels) {
        channelById.emplace(channel.id, &channel);
        if (channel.id == 0) {
            errors.push_back(
                {SceneErrorCode::ValueOutOfRange, 0, "channel id must not be zero"});
        }
        if (!channelIds.insert(channel.id).second) {
            errors.push_back({SceneErrorCode::DuplicateChannelId, channel.id,
                              "duplicate channel id " + std::to_string(channel.id)});
        }
        if (channel.sourceKind == SourceKind::VirtualInput) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, channel.id,
                              "channel " + std::to_string(channel.id) +
                                  " uses a virtual input; virtual endpoints are "
                                  "planned but not implemented yet"});
        }
        if (channel.playbackFile.size() > kMaxPlaybackPathChars ||
            channel.playbackFile.find('\0') != std::string::npos) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, channel.id,
                              "channel " + std::to_string(channel.id) +
                                  " playbackFile is not a usable path"});
        }
        if (!std::isfinite(channel.trimDb) || channel.trimDb < kMinTrimDb ||
            channel.trimDb > kMaxTrimDb) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, channel.id,
                              "channel " + std::to_string(channel.id) +
                                  " trimDb out of range [-12, 12]"});
        }
        if (!std::isfinite(channel.pan) || channel.pan < kMinPan || channel.pan > kMaxPan) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, channel.id,
                              "channel " + std::to_string(channel.id) +
                                  " pan out of range [-1, 1]"});
        }
        if (channel.layout == ChannelLayout::Mono) {
            if (channel.inputChannels.size() != 1 || channel.inputChannels[0] < 0) {
                errors.push_back({SceneErrorCode::ValueOutOfRange, channel.id,
                                  "channel " + std::to_string(channel.id) + " inputChannels " +
                                      describeMapping(channel.inputChannels) +
                                      " must contain exactly one non-negative index"});
            }
        } else if (channel.inputChannels.size() != 2 || channel.inputChannels[0] < 0 ||
                   channel.inputChannels[1] < 0 ||
                   channel.inputChannels[0] == channel.inputChannels[1]) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, channel.id,
                              "channel " + std::to_string(channel.id) + " inputChannels " +
                                  describeMapping(channel.inputChannels) +
                                  " must contain exactly two distinct non-negative indexes"});
        }
        validateStrip("channel", channel, errors);
    }

    std::unordered_set<std::uint32_t> outputIds;
    outputIds.reserve(scene.outputs.size() * 2 + 1);
    std::unordered_map<std::uint32_t, const Output*> outputById;
    outputById.reserve(scene.outputs.size() * 2 + 1);
    for (const Output& output : scene.outputs) {
        outputById.emplace(output.id, &output);
        if (output.id == 0) {
            errors.push_back(
                {SceneErrorCode::ValueOutOfRange, 0, "output id must not be zero"});
        }
        if (!outputIds.insert(output.id).second) {
            errors.push_back({SceneErrorCode::DuplicateOutputId, output.id,
                              "duplicate output id " + std::to_string(output.id)});
        }
        if (output.kind == OutputKind::VirtualOutput) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, output.id,
                              "output " + std::to_string(output.id) +
                                  " uses a virtual output; virtual endpoints are "
                                  "planned but not implemented yet"});
        }
        if (output.firstChannel < 0 || output.firstChannel > kMaxOutputFirstChannel) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, output.id,
                              "output " + std::to_string(output.id) + " firstChannel " +
                                  std::to_string(output.firstChannel) +
                                  " must be a channel offset from 0 to " +
                                  std::to_string(kMaxOutputFirstChannel)});
        }
        validateStrip("output", output, errors);
    }
    {
        int monitors = 0;
        for (const Output& output : scene.outputs) monitors += output.monitor ? 1 : 0;
        if (monitors > 1) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                              "scene has " + std::to_string(monitors) +
                                  " monitor outputs, expected at most 1"});
        }
    }

    // Buses (schema 9). The strip body is validated like a channel/output; the
    // id set is needed by sends and by inserts keyed off a bus.
    std::unordered_set<std::uint32_t> busIds;
    busIds.reserve(scene.buses.size() * 2 + 1);
    std::unordered_map<std::uint32_t, const Bus*> busById;
    busById.reserve(scene.buses.size() * 2 + 1);
    for (const Bus& bus : scene.buses) {
        busById.emplace(bus.id, &bus);
        if (bus.id == 0) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, 0, "bus id must not be zero"});
        } else if (!busIds.insert(bus.id).second) {
            errors.push_back({SceneErrorCode::DuplicateBusId, bus.id,
                              "duplicate bus id " + std::to_string(bus.id)});
        }
        validateStrip("bus", bus, errors);
        if (!std::isfinite(bus.trimDb) || bus.trimDb < kMinTrimDb || bus.trimDb > kMaxTrimDb) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, bus.id,
                              "bus " + std::to_string(bus.id) + " trim out of range"});
        }
    }

    // Side-chain routing is validated in a second pass so an insert may point
    // at a strip or bus declared later in the file.
    const auto checkInsertSideChains = [&](const char* kind, const Strip& strip) {
        for (const InsertSlot& slot : strip.inserts) {
            if (slot.sideChainSource == SideChainSource::None) {
                if (slot.sideChainSourceId != 0) {
                    errors.push_back({SceneErrorCode::ValueOutOfRange, strip.id,
                                      std::string(kind) + " " + std::to_string(strip.id) +
                                          " insert " + std::to_string(slot.id) +
                                          " has a side-chain source id but source None"});
                }
                continue;
            }
            if (slot.sideChainSourceId == 0) {
                errors.push_back({SceneErrorCode::ValueOutOfRange, strip.id,
                                  std::string(kind) + " " + std::to_string(strip.id) +
                                      " insert " + std::to_string(slot.id) +
                                      " side-chain source id must not be zero"});
                continue;
            }
            switch (slot.sideChainSource) {
                case SideChainSource::Channel:
                    if (!channelIds.contains(slot.sideChainSourceId)) {
                        errors.push_back({SceneErrorCode::UnknownSideChainSourceId, strip.id,
                                          std::string(kind) + " " + std::to_string(strip.id) +
                                              " insert " + std::to_string(slot.id) +
                                              " side-chain references unknown channel " +
                                              std::to_string(slot.sideChainSourceId)});
                    } else if (std::string_view(kind) == "channel" &&
                               strip.id == slot.sideChainSourceId) {
                        errors.push_back({SceneErrorCode::ValueOutOfRange, strip.id,
                                          std::string(kind) + " " + std::to_string(strip.id) +
                                              " insert " + std::to_string(slot.id) +
                                              " side-chain taps its own channel (feedback loop)"});
                    }
                    break;
                case SideChainSource::Output:
                    if (!outputIds.contains(slot.sideChainSourceId)) {
                        errors.push_back({SceneErrorCode::UnknownSideChainSourceId, strip.id,
                                          std::string(kind) + " " + std::to_string(strip.id) +
                                              " insert " + std::to_string(slot.id) +
                                              " side-chain references unknown output " +
                                              std::to_string(slot.sideChainSourceId)});
                    } else if (std::string_view(kind) == "output" &&
                               strip.id == slot.sideChainSourceId) {
                        errors.push_back({SceneErrorCode::ValueOutOfRange, strip.id,
                                          std::string(kind) + " " + std::to_string(strip.id) +
                                              " insert " + std::to_string(slot.id) +
                                              " side-chain taps its own output (feedback loop)"});
                    }
                    break;
                case SideChainSource::Bus:
                    if (!busIds.contains(slot.sideChainSourceId)) {
                        errors.push_back({SceneErrorCode::UnknownSideChainSourceId, strip.id,
                                          std::string(kind) + " " + std::to_string(strip.id) +
                                              " insert " + std::to_string(slot.id) +
                                              " side-chain references unknown bus " +
                                              std::to_string(slot.sideChainSourceId)});
                    } else if (std::string_view(kind) == "bus" &&
                               strip.id == slot.sideChainSourceId) {
                        errors.push_back({SceneErrorCode::ValueOutOfRange, strip.id,
                                          std::string(kind) + " " + std::to_string(strip.id) +
                                              " insert " + std::to_string(slot.id) +
                                              " side-chain taps its own bus (feedback loop)"});
                    }
                    break;
                case SideChainSource::None:
                    break;
            }
            if (!std::isfinite(slot.sideChainGainDb) || slot.sideChainGainDb < kMinGainDb ||
                slot.sideChainGainDb > kMaxGainDb) {
                errors.push_back({SceneErrorCode::ValueOutOfRange, strip.id,
                                  std::string(kind) + " " + std::to_string(strip.id) + " insert " +
                                      std::to_string(slot.id) +
                                      " side-chain gainDb out of range [-60, 12]"});
            }
        }
    };
    for (const Channel& channel : scene.channels) checkInsertSideChains("channel", channel);
    for (const Output& output : scene.outputs) checkInsertSideChains("output", output);
    for (const Bus& bus : scene.buses) checkInsertSideChains("bus", bus);

    const auto checkTap = [&](std::uint32_t channelId, const Tap& tap, const std::string& what) {
        if (tap.kind != Tap::Kind::Item) {
            return;
        }
        const auto channel = channelById.find(channelId);
        if (channel == channelById.end()) {
            return; // the unknown channel is reported by the caller
        }
        // One rule, the same one the engine resolves the tap with: the id (and,
        // when the tap names it, the type) must name a chain row. Zero is not
        // special - an Eq row is id 0, and the patch view offers it as a tap
        // source, so rejecting zero here would save a scene that cannot be
        // loaded again.
        for (const ChainItem& item : channel->second->chain) {
            if (item.id == tap.itemId && (!tap.hasItemType || item.type == tap.itemType)) {
                return;
            }
        }
        errors.push_back({SceneErrorCode::UnknownTapItem, channelId,
                          what + " tap references unknown chain item " +
                              std::to_string(tap.itemId)});
    };

    // Destination taps name a row in the receiving strip: same rule as the
    // source tap, checked against the destination chain.
    const auto checkBusTap = [&](std::uint32_t busId, const Tap& tap, const std::string& what) {
        if (tap.kind != Tap::Kind::Item) return;
        const auto bus = busById.find(busId);
        if (bus == busById.end()) return;
        for (const ChainItem& item : bus->second->chain) {
            if (item.id == tap.itemId && (!tap.hasItemType || item.type == tap.itemType)) return;
        }
        errors.push_back({SceneErrorCode::UnknownTapItem, busId,
                          what + " tap references unknown chain item " +
                              std::to_string(tap.itemId)});
    };

    const auto checkOutputTap = [&](std::uint32_t outputId, const Tap& tap,
                                    const std::string& what) {
        if (tap.kind != Tap::Kind::Item) return;
        const auto output = outputById.find(outputId);
        if (output == outputById.end()) return;
        for (const ChainItem& item : output->second->chain) {
            if (item.id == tap.itemId && (!tap.hasItemType || item.type == tap.itemType)) return;
        }
        errors.push_back({SceneErrorCode::UnknownTapItem, outputId,
                          what + " tap references unknown chain item " +
                              std::to_string(tap.itemId)});
    };

    std::unordered_set<std::uint64_t> routePairs;
    routePairs.reserve(scene.routes.size() * 2 + 1);
    for (const Route& route : scene.routes) {
        if (route.channelId == 0) {
            errors.push_back(
                {SceneErrorCode::ValueOutOfRange, 0, "route channelId must not be zero"});
        }
        if (route.outputId == 0) {
            errors.push_back(
                {SceneErrorCode::ValueOutOfRange, 0, "route outputId must not be zero"});
        }
        const std::uint64_t pair =
            (static_cast<std::uint64_t>(route.channelId) << 32) | route.outputId;
        if (!routePairs.insert(pair).second) {
            errors.push_back({SceneErrorCode::DuplicateRoute, route.channelId,
                              "duplicate route (" + std::to_string(route.channelId) + ", " +
                                  std::to_string(route.outputId) + ")"});
        }
        if (route.channelId != 0 && !channelIds.contains(route.channelId)) {
            errors.push_back({SceneErrorCode::UnknownChannelInRoute, route.channelId,
                              "route references unknown channel " +
                                  std::to_string(route.channelId)});
        }
        if (route.outputId != 0 && !outputIds.contains(route.outputId)) {
            errors.push_back({SceneErrorCode::UnknownOutputInRoute, route.outputId,
                              "route references unknown output " +
                                  std::to_string(route.outputId)});
        }
        if (!std::isfinite(route.sendGainDb) || route.sendGainDb < kMinGainDb ||
            route.sendGainDb > kMaxGainDb) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, route.channelId,
                              "route (" + std::to_string(route.channelId) + ", " +
                                  std::to_string(route.outputId) +
                                  ") sendGainDb out of range [-60, 12]"});
        }
        if (route.sendGainDbR.has_value() &&
            (!std::isfinite(*route.sendGainDbR) || *route.sendGainDbR < kMinGainDb ||
             *route.sendGainDbR > kMaxGainDb)) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, route.channelId,
                              "route (" + std::to_string(route.channelId) + ", " +
                                  std::to_string(route.outputId) +
                                  ") sendGainDbR out of range [-60, 12]"});
        }
        checkTap(route.channelId, route.tap,
                 "route (" + std::to_string(route.channelId) + ", " +
                     std::to_string(route.outputId) + ")");
        checkOutputTap(route.outputId, route.destTap,
                       "route (" + std::to_string(route.channelId) + ", " +
                           std::to_string(route.outputId) + ") destination");
    }

    std::unordered_set<std::uint64_t> busSendPairs;
    busSendPairs.reserve(scene.busSends.size() * 2 + 1);
    for (const BusSend& send : scene.busSends) {
        if (send.channelId == 0) {
            errors.push_back(
                {SceneErrorCode::ValueOutOfRange, 0, "bus send channelId must not be zero"});
        }
        if (send.busId == 0) {
            errors.push_back(
                {SceneErrorCode::ValueOutOfRange, 0, "bus send busId must not be zero"});
        }
        const std::uint64_t pair =
            (static_cast<std::uint64_t>(send.channelId) << 32) | send.busId;
        if (!busSendPairs.insert(pair).second) {
            errors.push_back({SceneErrorCode::DuplicateBusSend, send.channelId,
                              "duplicate bus send (" + std::to_string(send.channelId) + ", " +
                                  std::to_string(send.busId) + ")"});
        }
        if (send.channelId != 0 && !channelIds.contains(send.channelId)) {
            errors.push_back({SceneErrorCode::UnknownChannelInSend, send.channelId,
                              "bus send references unknown channel " +
                                  std::to_string(send.channelId)});
        }
        if (send.busId != 0 && !busIds.contains(send.busId)) {
            errors.push_back({SceneErrorCode::UnknownBusInSend, send.busId,
                              "bus send references unknown bus " + std::to_string(send.busId)});
        }
        if (!std::isfinite(send.sendGainDb) || send.sendGainDb < kMinGainDb ||
            send.sendGainDb > kMaxGainDb) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, send.channelId,
                              "bus send (" + std::to_string(send.channelId) + ", " +
                                  std::to_string(send.busId) +
                                  ") sendGainDb out of range [-60, 12]"});
        }
        if (send.sendGainDbR.has_value() &&
            (!std::isfinite(*send.sendGainDbR) || *send.sendGainDbR < kMinGainDb ||
             *send.sendGainDbR > kMaxGainDb)) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, send.channelId,
                              "bus send (" + std::to_string(send.channelId) + ", " +
                                  std::to_string(send.busId) +
                                  ") sendGainDbR out of range [-60, 12]"});
        }
        checkTap(send.channelId, send.tap,
                 "bus send (" + std::to_string(send.channelId) + ", " +
                     std::to_string(send.busId) + ")");
        checkBusTap(send.busId, send.destTap,
                    "bus send (" + std::to_string(send.channelId) + ", " +
                        std::to_string(send.busId) + ") destination");
    }

    std::unordered_set<std::uint64_t> busRoutePairs;
    busRoutePairs.reserve(scene.busRoutes.size() * 2 + 1);
    for (const BusRoute& route : scene.busRoutes) {
        if (route.busId == 0) {
            errors.push_back(
                {SceneErrorCode::ValueOutOfRange, 0, "bus route busId must not be zero"});
        }
        if (route.outputId == 0) {
            errors.push_back(
                {SceneErrorCode::ValueOutOfRange, 0, "bus route outputId must not be zero"});
        }
        const std::uint64_t pair =
            (static_cast<std::uint64_t>(route.busId) << 32) | route.outputId;
        if (!busRoutePairs.insert(pair).second) {
            errors.push_back({SceneErrorCode::DuplicateBusRoute, route.busId,
                              "duplicate bus route (" + std::to_string(route.busId) + ", " +
                                  std::to_string(route.outputId) + ")"});
        }
        if (route.busId != 0 && !busIds.contains(route.busId)) {
            errors.push_back({SceneErrorCode::UnknownBusInRoute, route.busId,
                              "bus route references unknown bus " + std::to_string(route.busId)});
        }
        if (route.outputId != 0 && !outputIds.contains(route.outputId)) {
            errors.push_back({SceneErrorCode::UnknownOutputInBusRoute, route.outputId,
                              "bus route references unknown output " +
                                  std::to_string(route.outputId)});
        }
        if (!std::isfinite(route.sendGainDb) || route.sendGainDb < kMinGainDb ||
            route.sendGainDb > kMaxGainDb) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, route.busId,
                              "bus route (" + std::to_string(route.busId) + ", " +
                                  std::to_string(route.outputId) +
                                  ") sendGainDb out of range [-60, 12]"});
        }
        if (route.sendGainDbR.has_value() &&
            (!std::isfinite(*route.sendGainDbR) || *route.sendGainDbR < kMinGainDb ||
             *route.sendGainDbR > kMaxGainDb)) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, route.busId,
                              "bus route (" + std::to_string(route.busId) + ", " +
                                  std::to_string(route.outputId) +
                                  ") sendGainDbR out of range [-60, 12]"});
        }
        checkBusTap(route.busId, route.tap,
                    "bus route (" + std::to_string(route.busId) + ", " +
                        std::to_string(route.outputId) + ")");
        checkOutputTap(route.outputId, route.destTap,
                       "bus route (" + std::to_string(route.busId) + ", " +
                           std::to_string(route.outputId) + ") destination");
    }

    std::unordered_set<std::uint64_t> busBusPairs;
    busBusPairs.reserve(scene.busBusSends.size() * 2 + 1);
    for (const BusBusSend& send : scene.busBusSends) {
        if (send.fromBusId == 0 || send.toBusId == 0) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, send.fromBusId,
                              "bus-bus send ids must not be zero"});
        }
        const std::uint64_t pair =
            (static_cast<std::uint64_t>(send.fromBusId) << 32) | send.toBusId;
        if (!busBusPairs.insert(pair).second) {
            errors.push_back({SceneErrorCode::DuplicateBusSend, send.fromBusId,
                              "duplicate bus-bus send (" + std::to_string(send.fromBusId) +
                                  ", " + std::to_string(send.toBusId) + ")"});
        }
        if (send.fromBusId != 0 && !busIds.contains(send.fromBusId)) {
            errors.push_back({SceneErrorCode::UnknownBusInSend, send.fromBusId,
                              "bus-bus send references unknown bus " +
                                  std::to_string(send.fromBusId)});
        }
        if (send.toBusId != 0 && !busIds.contains(send.toBusId)) {
            errors.push_back({SceneErrorCode::UnknownBusInSend, send.toBusId,
                              "bus-bus send references unknown bus " +
                                  std::to_string(send.toBusId)});
        }
        if (send.fromBusId != 0 && send.fromBusId == send.toBusId) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, send.fromBusId,
                              "bus-bus send (" + std::to_string(send.fromBusId) + ", " +
                                  std::to_string(send.toBusId) + ") taps its own bus"});
        }
        if (!std::isfinite(send.sendGainDb) || send.sendGainDb < kMinGainDb ||
            send.sendGainDb > kMaxGainDb) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, send.fromBusId,
                              "bus-bus send (" + std::to_string(send.fromBusId) + ", " +
                                  std::to_string(send.toBusId) +
                                  ") sendGainDb out of range [-60, 12]"});
        }
        if (send.sendGainDbR.has_value() &&
            (!std::isfinite(*send.sendGainDbR) || *send.sendGainDbR < kMinGainDb ||
             *send.sendGainDbR > kMaxGainDb)) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, send.fromBusId,
                              "bus-bus send (" + std::to_string(send.fromBusId) + ", " +
                                  std::to_string(send.toBusId) +
                                  ") sendGainDbR out of range [-60, 12]"});
        }
        checkBusTap(send.fromBusId, send.tap,
                    "bus-bus send (" + std::to_string(send.fromBusId) + ", " +
                        std::to_string(send.toBusId) + ")");
        checkBusTap(send.toBusId, send.destTap,
                    "bus-bus send (" + std::to_string(send.fromBusId) + ", " +
                        std::to_string(send.toBusId) + ") destination");
    }
    if (!scene.busBusSends.empty()) {
        std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> adj;
        adj.reserve(scene.busBusSends.size() * 2 + 1);
        for (const auto& send : scene.busBusSends) {
            // Self-loops get their own error above; keep them out of the
            // cycle search so one bad edge is not reported twice.
            if (send.fromBusId == send.toBusId) continue;
            adj[send.fromBusId].push_back(send.toBusId);
        }
        std::unordered_map<std::uint32_t, int> state;
        std::function<bool(std::uint32_t)> dfs = [&](std::uint32_t id) {
            state[id] = 1;
            for (std::uint32_t next : adj[id]) {
                if (state[next] == 1) return true;
                if (state[next] == 0 && dfs(next)) return true;
            }
            state[id] = 2;
            return false;
        };
        for (const auto& [id, _] : adj) {
            if (state[id] == 0 && dfs(id)) {
                errors.push_back({SceneErrorCode::ValueOutOfRange, id,
                                  "bus-bus sends contain a cycle"});
                break;
            }
        }
    }

    if (!isSupportedSampleRate(scene.sampleRate)) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                          "sampleRate " + std::to_string(scene.sampleRate) +
                              " is not one of 44100, 48000, 88200, 96000"});
    }

    if (scene.audio.has_value()) {
        const auto& watched = scene.audio->watchedDevices;
        if (scene.audio->wasapiProbeCapEnabled
            && (scene.audio->wasapiProbeCapChannels < 2
                || scene.audio->wasapiProbeCapChannels > 64)) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                              "wasapiProbeCapChannels out of range [2, 64]"});
        }
        if (watched.size() > kMaxWatchedDevices) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                              "scene watches " + std::to_string(watched.size()) +
                                  " devices, expected at most 64"});
        }
        std::unordered_set<std::uint64_t> watchedKeys;
        watchedKeys.reserve(watched.size() * 2 + 1);
        for (const WatchedDevice& device : watched) {
            const bool known = device.isInput ? channelIds.contains(device.stripId)
                                              : outputIds.contains(device.stripId);
            if (device.stripId == 0 || !known) {
                errors.push_back({SceneErrorCode::UnknownWatchedDevice, device.stripId,
                                  std::string("watched ") +
                                      (device.isInput ? "input" : "output") + " strip " +
                                      std::to_string(device.stripId) + " does not exist"});
                continue;
            }
            const std::uint64_t key =
                (device.isInput ? 1ull : 0ull) << 32 | static_cast<std::uint64_t>(device.stripId);
            if (!watchedKeys.insert(key).second) {
                errors.push_back({SceneErrorCode::UnknownWatchedDevice, device.stripId,
                                  std::string("watched ") +
                                      (device.isInput ? "input" : "output") + " strip " +
                                      std::to_string(device.stripId) + " is listed twice"});
            }
        }
    }

    return errors;
}

} // namespace pluginrack
