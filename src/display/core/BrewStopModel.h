#ifndef BREWSTOPMODEL_H
#define BREWSTOPMODEL_H

// Predicts how much weight still reaches the scale after a brew is stopped, and learns it from past shots.
// Plain C++ on purpose: test/test_brew_stop_model runs it on the host.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>

// Remaining weight = drip + lag * flow. Scale and control lag scale with flow, the drip out of the basket and spouts
// mostly does not; one lead time for both (the previous model) could not fit a 1.3 g/s and a 4 g/s shot at once.
struct BrewStopParams {
    double drip = 1.0; // g
    double lag = 0.8;  // s

    static constexpr double MAX_DRIP = 5.0;
    static constexpr double MAX_LAG = 2.0;
    static constexpr double MAX_REMAINING = 10.0; // g; bounds what a corrupted flow rate can do to a shot

    // flow in g/s. Pass endsShot = false when the pump keeps running after the target: nothing drips out then.
    double remaining(double flow, bool endsShot = true) const {
        return std::clamp((endsShot ? drip : 0.0) + lag * flow, 0.0, MAX_REMAINING);
    }
};

// Least-squares fit of BrewStopParams over the last shots, pulled towards `base` so that a few shots, or many shots at
// the same flow, cannot produce a wild split between the two terms.
class BrewStopModel {
  public:
    static constexpr size_t MAX_SHOTS = 12;

    explicit BrewStopModel(BrewStopParams base = {}, const std::string &shots = "") : base(base) {
        const char *p = shots.c_str();
        while (*p != '\0') {
            char *end;
            const double flow = strtod(p, &end);
            if (end == p || *end != ':')
                break;
            p = end + 1;
            const double added = strtod(p, &end);
            if (end == p)
                break;
            push(flow, added);
            p = *end == ',' ? end + 1 : end;
        }
    }

    // One shot: flow (g/s) when it was stopped, and the weight (g) that arrived afterwards. The surprise is bounded
    // rather than rejected: a bad reading does little damage, and a real change (new scale, new basket) is still learned.
    void addShot(double flow, double added) {
        const double expected = fit().remaining(flow);
        push(flow, std::clamp(added, expected - MAX_SURPRISE, expected + MAX_SURPRISE));
    }

    BrewStopParams fit() const {
        double a = 1.0 / (DRIP_SPREAD * DRIP_SPREAD), b = 0.0, c = 1.0 / (LAG_SPREAD * LAG_SPREAD), u = 0.0, v = 0.0;
        for (size_t i = 0; i < count; i++) {
            const double w = 1.0 / (SHOT_NOISE * SHOT_NOISE);
            const double error = shots[i].added - base.drip - base.lag * shots[i].flow;
            a += w;
            b += w * shots[i].flow;
            c += w * shots[i].flow * shots[i].flow;
            u += w * error;
            v += w * error * shots[i].flow;
        }
        // Solve for drip, then for the best lag given the bounded drip, then for the best drip given the bounded lag.
        BrewStopParams result;
        result.drip = std::clamp(base.drip + (c * u - b * v) / (a * c - b * b), 0.0, BrewStopParams::MAX_DRIP);
        result.lag = std::clamp(base.lag + (v - b * (result.drip - base.drip)) / c, 0.0, BrewStopParams::MAX_LAG);
        result.drip = std::clamp(base.drip + (u - b * (result.lag - base.lag)) / a, 0.0, BrewStopParams::MAX_DRIP);
        return result;
    }

    std::string serialize() const {
        std::string out;
        char buf[32];
        for (size_t i = 0; i < count; i++) {
            snprintf(buf, sizeof(buf), "%s%.2f:%.2f", i > 0 ? "," : "", shots[i].flow, shots[i].added);
            out += buf;
        }
        return out;
    }

  private:
    struct Shot {
        float flow;
        float added;
    };

    static constexpr double MAX_SURPRISE = 3.0; // g
    static constexpr double DRIP_SPREAD = 1.5;  // g, how far the truth may plausibly be from base
    static constexpr double LAG_SPREAD = 0.5;   // s
    static constexpr double SHOT_NOISE = 0.6;   // g, shot-to-shot scatter

    void push(double flow, double added) {
        if (count == MAX_SHOTS) {
            std::copy(shots + 1, shots + count, shots);
            count--;
        }
        shots[count++] = {static_cast<float>(flow), static_cast<float>(added)};
    }

    BrewStopParams base;
    Shot shots[MAX_SHOTS]{};
    size_t count = 0;
};

// Remembers the last time the weight signal did something coffee cannot do: a jump (bumped or lifted cup, tare) or a gap
// (scale dropout). Times are millis(); only differences are used, so the rollover is harmless.
class ScaleGlitchDetector {
  public:
    void update(double weight, unsigned long now) {
        if (seen) {
            const unsigned long gap = now - lastAt;
            if (gap > MAX_GAP_MS || std::fabs(weight - lastWeight) > JUMP_G + MAX_FLOW_G_PER_MS * gap) {
                glitched = true;
                glitchAt = now;
            }
        }
        seen = true;
        lastWeight = weight;
        lastAt = now;
    }

    // True if the last `window` ms were free of glitches and the scale is still reporting.
    bool isClean(unsigned long now, unsigned long window) const {
        return seen && now - lastAt <= MAX_GAP_MS && !(glitched && now - glitchAt <= window);
    }

    double getWeight() const { return lastWeight; }

  private:
    static constexpr unsigned long MAX_GAP_MS = 1000;
    static constexpr double JUMP_G = 1.5;
    static constexpr double MAX_FLOW_G_PER_MS = 0.010;

    bool seen = false;
    bool glitched = false;
    double lastWeight = 0.0;
    unsigned long lastAt = 0;
    unsigned long glitchAt = 0;
};

// Watches the scale for a few seconds after a shot stopped on weight. Deliberately independent of the brew process, which
// is deleted as soon as the brew switch is turned off.
class BrewStopObserver {
  public:
    static constexpr unsigned long SETTLE_MS = 4000;

    void begin(double flow, double weight, const ScaleGlitchDetector &detector, unsigned long now) {
        pending = true;
        stopFlow = flow;
        stopWeight = weight;
        stoppedAt = now;
        scale = detector;
    }

    void cancel() { pending = false; }

    void updateWeight(double weight, unsigned long now) {
        if (pending)
            scale.update(weight, now);
    }

    // True once, when a trustworthy observation is ready.
    bool poll(unsigned long now, double &flow, double &added) {
        const unsigned long elapsed = now - stoppedAt;
        if (!pending || elapsed < SETTLE_MS)
            return false;
        pending = false;
        flow = stopFlow;
        added = scale.getWeight() - stopWeight;
        // The flow rate comes from the SETTLE_MS before the stop, so that stretch has to be clean as well.
        return elapsed < SETTLE_MS + MAX_LATE_MS && scale.isClean(now, elapsed + SETTLE_MS) && flow >= MIN_FLOW &&
               flow <= MAX_FLOW && added >= 0.0 && added <= MAX_ADDED;
    }

  private:
    static constexpr unsigned long MAX_LATE_MS = 1500;
    static constexpr double MIN_FLOW = 0.2; // g/s
    static constexpr double MAX_FLOW = 8.0;
    static constexpr double MAX_ADDED = 15.0; // g

    bool pending = false;
    double stopFlow = 0.0;
    double stopWeight = 0.0;
    unsigned long stoppedAt = 0;
    ScaleGlitchDetector scale;
};

#endif // BREWSTOPMODEL_H
