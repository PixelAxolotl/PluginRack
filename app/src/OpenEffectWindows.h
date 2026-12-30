#pragma once

#include "DeEsserWindow.h"
#include "DelayWindow.h"
#include "DynamicsWindow.h"
#include "EQWindow.h"
#include "EffectEdits.h"
#include "FeedbackSuppressorWindow.h"
#include "GeneratorWindow.h"
#include "LimiterWindow.h"
#include "MultibandWindow.h"
#include "ReverbWindow.h"
#include "SaturationWindow.h"
#include "SpectralDenoiserWindow.h"

namespace effectedit {

// Brings every open effect window of one strip up to date, see follow(). The
// mixer strips and the rack call this in their four-times-a-second pass; a
// window that is not open is null.
template <typename Strip>
void followStrip(const Strip& strip, EQWindow* eq, DynamicsWindow* dynamics, MultibandWindow* multiband,
                 DeEsserWindow* deEsser, LimiterWindow* limiter, FeedbackSuppressorWindow* feedback,
                 SpectralDenoiserWindow* denoiser, GeneratorWindow* generator, SaturationWindow* saturation,
                 ReverbWindow* reverb, DelayWindow* delay) {
    if (eq != nullptr)
        eq->showStrip(strip.eqBands, strip.eqDelayMs, strip.eqPhaseFlip.get(), !strip.eqBypassed.get());
    follow(dynamics, strip.effects);
    if (dynamics != nullptr)
        for (const auto& effect : strip.effects)
            if (effect.id == dynamics->getGate().id && !(effect == dynamics->getGate())) dynamics->setGate(effect);
    follow(multiband, strip.multibandEffects);
    follow(deEsser, strip.deEsserEffects);
    follow(limiter, strip.limiterEffects);
    follow(feedback, strip.feedbackSuppressorEffects);
    follow(denoiser, strip.spectralDenoiserEffects);
    follow(generator, strip.generatorEffects);
    follow(saturation, strip.saturationEffects);
    follow(reverb, strip.reverbEffects);
    follow(delay, strip.delayEffects);
}

// The levels the live dot of a saturation window shows; the audio thread
// writes them without a lock.
template <typename Strip>
pluginrack::SaturationLevels saturationLevels(const Strip& strip, std::uint32_t effectId) {
    for (std::size_t i = 0; i < strip.saturationEffects.size() && i < strip.saturationMeters.size(); ++i)
        if (strip.saturationEffects[i].id == effectId) return strip.saturationMeters[i].read();
    return {};
}

} // namespace effectedit
