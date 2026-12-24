#pragma once
#include <juce_core/juce_core.h>
#include <array>
#include <cmath>
#include <vector>

// Band-limited reading between samples: Kaiser-windowed sinc, from tables made once per process.
//
// At or below the original pitch the filter passes everything up to the file's Nyquist frequency (and
// reading exactly on a sample returns that sample). Above it, the filter closes as the pitch rises, so
// high notes don't alias. Higher notes use more points, because the filter has to be narrower.
class Interpolator
{
public:
    static constexpr int maxTaps = 64;
    static constexpr int phases = 256;

    struct Bank
    {
        int taps = 16;
        std::vector<float> table;   // (phases + 1) rows of `taps`
    };

    static const Interpolator& get()
    {
        static const Interpolator instance;
        return instance;
    }

    // The table for a playback increment (file samples per output sample)
    const Bank& bankFor (double increment) const noexcept
    {
        const auto inc = std::abs (increment);
        if (inc <= 1.02)
            return banks[0];
        const auto step = (int) std::ceil (std::log2 (inc) * stepsPerOctave - 0.02);
        return banks[(size_t) juce::jlimit (1, numBanks - 1, step)];
    }

    // The filter's points for a position `fraction` (0–1) after the sample at taps / 2 - 1
    static void weights (const Bank& bank, float fraction, float* out) noexcept
    {
        const auto x = fraction * (float) phases;
        const int row = juce::jlimit (0, phases - 1, (int) x);
        const auto f = x - (float) row;
        const auto* a = bank.table.data() + (size_t) (row * bank.taps);
        const auto* b = a + bank.taps;
        for (int i = 0; i < bank.taps; ++i)
            out[i] = a[i] + f * (b[i] - a[i]);
    }

    static float apply (const float* w, const float* x, int taps) noexcept
    {
        // Eight running sums let the compiler use vector instructions without changing the maths rules
        float s[8] {};
        for (int i = 0; i < taps; i += 8)
            for (int k = 0; k < 8; ++k)
                s[k] += w[i + k] * x[i + k];
        return ((s[0] + s[4]) + (s[1] + s[5])) + ((s[2] + s[6]) + (s[3] + s[7]));
    }

private:
    static constexpr int stepsPerOctave = 4, numBanks = 13;   // up to three octaves up

    std::array<Bank, numBanks> banks;

    static double bessel (double x)
    {
        double sum = 1, term = 1;
        for (int k = 1; k < 40; ++k)
        {
            term *= (x / (2.0 * k)) * (x / (2.0 * k));
            sum += term;
        }
        return sum;
    }

    Interpolator()
    {
        constexpr double beta = 7.4;   // about 74 dB of rejection
        const auto norm = 1.0 / bessel (beta);
        for (int n = 0; n < numBanks; ++n)
        {
            auto& bank = banks[(size_t) n];
            const auto ratio = std::exp2 ((double) n / stepsPerOctave);
            bank.taps = n == 0 ? 16 : ratio <= 2.01 ? 32 : maxTaps;
            const auto cutoff = 1.0 / ratio;
            const auto half = bank.taps / 2;
            bank.table.resize ((size_t) ((phases + 1) * bank.taps));
            for (int p = 0; p <= phases; ++p)
            {
                const auto fraction = (double) p / phases;
                double sum = 0;
                auto* row = bank.table.data() + (size_t) (p * bank.taps);
                for (int i = 0; i < bank.taps; ++i)
                {
                    const auto t = (double) (i - (half - 1)) - fraction;
                    const auto u = t / half;
                    const auto window = std::abs (u) < 1.0 ? bessel (beta * std::sqrt (1.0 - u * u)) * norm : 0.0;
                    const auto a = juce::MathConstants<double>::pi * cutoff * t;
                    const auto sinc = std::abs (a) < 1.0e-9 ? 1.0 : std::sin (a) / a;
                    const auto value = cutoff * sinc * window;
                    row[i] = (float) value;
                    sum += value;
                }
                for (int i = 0; i < bank.taps; ++i)
                    row[i] = (float) (row[i] / sum);   // constant level at every position
            }
        }
    }
};
