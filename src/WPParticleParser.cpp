#include "WPParticleParser.hpp"
#include "WPMapSequenceParse.hpp"
#include "Particle/ParticleEmitter.h"
#include "Particle/ParticleModify.h"
#include "Particle/ParticleSystem.h"
#include "Particle/BlendWindow.h"
#include "Particle/HsvColor.h"
#include "Particle/ParticleCollision.h"
#include "Particle/RemapValueOps.hpp"
#include <cassert>
#include <chrono>
#include <ctime>
#include <random>
#include <memory>
#include <algorithm>
#include <cmath>
#include <vector>
#include <string>
#include <sstream>

#include <Eigen/Dense>
#include <Eigen/Geometry>

#include "Utils/Logging.h"
#include "Utils/Algorism.h"
#include "Core/Random.hpp"

using namespace wallpaper;
using namespace Eigen;
namespace PM = ParticleModify;

namespace
{

inline void Color(Particle& p, const std::array<float, 3> min, const std::array<float, 3> max) {
    double               random = Random::get(0.0, 1.0);
    std::array<float, 3> result;
    for (int32_t i = 0; i < 3; i++) {
        result[i] = (float)algorism::lerp(random, min[i], max[i]);
    }
    PM::InitColor(p, result[0], result[1], result[2]);
}

inline Vector3d GenRandomVec3(const std::array<float, 3>& min, const std::array<float, 3>& max) {
    Vector3d result(3);
    for (int32_t i = 0; i < 3; i++) {
        result[i] = Random::get(min[i], max[i]);
    }
    return result;
}

} // namespace

struct SingleRandom {
    float       min { 0.0f };
    float       max { 0.0f };
    float       exponent { 1.0f };
    static void ReadFromJson(const nlohmann::json& j, SingleRandom& r) {
        GET_JSON_NAME_VALUE_NOWARN(j, "min", r.min);
        GET_JSON_NAME_VALUE_NOWARN(j, "max", r.max);
        GET_JSON_NAME_VALUE_NOWARN(j, "exponent", r.exponent);
    };
    // Apply exponent to a uniform [0,1] random value: pow(rand, exponent) skews toward min
    float get() const {
        float t = Random::get(0.0f, 1.0f);
        if (exponent != 1.0f) t = std::pow(t, exponent);
        return min + (max - min) * t;
    }
};
struct VecRandom {
    std::array<float, 3> min { 0.0f, 0.0f, 0.0f };
    std::array<float, 3> max { 0.0f, 0.0f, 0.0f };
    float                exponent { 1.0f };

    static void ReadFromJson(const nlohmann::json& j, VecRandom& r) {
        GET_JSON_NAME_VALUE_NOWARN(j, "min", r.min);
        GET_JSON_NAME_VALUE_NOWARN(j, "max", r.max);
    };
};
struct TurbulentRandom {
    float  scale { 1.0f };
    double timescale { 1.0f };
    float  offset { 0.0f };
    float  speedmin { 100.0f };
    float  speedmax { 250.0f };
    float  phasemin { 0.0f };
    float  phasemax { 0.1f };

    std::array<float, 3> forward { 0.0f, 1.0f, 0.0f }; // x y z
    std::array<float, 3> right { 0.0f, 0.0f, 1.0f };
    std::array<float, 3> up { 1.0f, 0.0f, 0.0f };

    static void ReadFromJson(const nlohmann::json& j, TurbulentRandom& r) {
        GET_JSON_NAME_VALUE_NOWARN(j, "scale", r.scale);
        GET_JSON_NAME_VALUE_NOWARN(j, "timescale", r.timescale);
        GET_JSON_NAME_VALUE_NOWARN(j, "offset", r.offset);
        GET_JSON_NAME_VALUE_NOWARN(j, "speedmin", r.speedmin);
        GET_JSON_NAME_VALUE_NOWARN(j, "speedmax", r.speedmax);
        GET_JSON_NAME_VALUE_NOWARN(j, "phasemin", r.phasemin);
        GET_JSON_NAME_VALUE_NOWARN(j, "phasemax", r.phasemax);
        GET_JSON_NAME_VALUE_NOWARN(j, "forward", r.forward);
        GET_JSON_NAME_VALUE_NOWARN(j, "right", r.right);
        GET_JSON_NAME_VALUE_NOWARN(j, "up", r.up);
    };
};
template<std::size_t N>
std::array<float, N> mapVertex(const std::array<float, N>& v, float (*oper)(float)) {
    std::array<float, N> result;
    std::transform(v.begin(), v.end(), result.begin(), oper);
    return result;
};

ParticleInitOp
WPParticleParser::genParticleInitOp(const nlohmann::json&                 wpj,
                                    std::span<const ParticleControlpoint> controlpoints) {
    using namespace std::placeholders;
    do {
        if (! wpj.contains("name")) break;
        std::string name;
        GET_JSON_NAME_VALUE(wpj, "name", name);

        if (name == "colorrandom") {
            VecRandom r;
            r.min = { 0.0f, 0.0f, 0.0f };
            r.max = { 255.0f, 255.0f, 255.0f };
            VecRandom::ReadFromJson(wpj, r);
            if (! wpj.contains("max")) r.max = r.min;

            return [=](Particle& p, double) {
                Color(p,
                      mapVertex(r.min,
                                [](float x) {
                                    return x / 255.0f;
                                }),
                      mapVertex(r.max, [](float x) {
                          return x / 255.0f;
                      }));
            };
        } else if (name == "lifetimerandom") {
            SingleRandom r = { 0.0f, 1.0f };
            SingleRandom::ReadFromJson(wpj, r);
            return [=](Particle& p, double) {
                float t = r.get();
                // When the wallpaper fixes min==max (common for star-field / warp
                // presets, e.g. Voyager starfield min=1 max=1), every particle in
                // a batch dies on exactly the same frame, producing a visible
                // death-pulse.  Add ±5% jitter so deaths stagger across several
                // frames naturally.  No-op when min != max already provides jitter.
                if (r.min == r.max && t > 0.0f) {
                    t *= 1.0f + Random::get(-0.05f, 0.05f);
                }
                PM::InitLifetime(p, t);
            };
        } else if (name == "sizerandom") {
            SingleRandom r = { 0.0f, 20.0f };
            SingleRandom::ReadFromJson(wpj, r);
            if (r.exponent != 1.0f) {
                LOG_INFO("sizerandom: min=%.2f max=%.2f exponent=%.2f", r.min, r.max, r.exponent);
            }
            return [=](Particle& p, double) {
                PM::InitSize(p, r.get());
            };
        } else if (name == "alpharandom") {
            SingleRandom r = { 0.05f, 1.0f };
            SingleRandom::ReadFromJson(wpj, r);
            return [=](Particle& p, double) {
                PM::InitAlpha(p, r.get());
            };
        } else if (name == "velocityrandom") {
            VecRandom r;
            r.min[0] = r.min[1] = -32.0f;
            r.max[0] = r.max[1] = 32.0f;
            VecRandom::ReadFromJson(wpj, r);
            // Optional sub-flag: when true, add the named controlpoint's per-
            // frame velocity (at scale 1.0) to the random init velocity at
            // spawn.  Lets a trail spawned from a moving CP inherit that
            // motion direction (mouse-following sparkles, drift rooted on a
            // moving spaceline CP).  Authors who need a randomised scaling
            // factor on top of the CP velocity should use the standalone
            // `inheritcontrolpointvelocity` initializer instead — this flag
            // intentionally has no `min` / `max` of its own because those
            // keys are already consumed by the vec3 random range.
            bool inherit_cp_vel = false;
            int  inherit_cp     = 0;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "inheritcontrolpointvelocity", inherit_cp_vel);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "controlpoint", inherit_cp);
            inherit_cp = ClampCpIndex(inherit_cp);
            const ParticleControlpoint* cp_data = controlpoints.data();
            usize                       cp_size = controlpoints.size();
            return [=](Particle& p, double) {
                auto result = GenRandomVec3(r.min, r.max);
                PM::ChangeVelocity(p, result[0], result[1], result[2]);
                if (inherit_cp_vel && (usize)inherit_cp < cp_size) {
                    Vector3d v = cp_data[inherit_cp].velocity;
                    PM::ChangeVelocity(p, v);
                }
            };
        } else if (name == "rotationrandom") {
            VecRandom r;
            r.max[2] = 2 * M_PI;
            VecRandom::ReadFromJson(wpj, r);
            return [=](Particle& p, double) {
                auto result = GenRandomVec3(r.min, r.max);
                PM::ChangeRotation(p, result[0], result[1], result[2]);
            };
        } else if (name == "angularvelocityrandom") {
            VecRandom r;
            r.min[2] = -5.0f;
            r.max[2] = 5.0f;
            VecRandom::ReadFromJson(wpj, r);
            return [=](Particle& p, double) {
                auto result = GenRandomVec3(r.min, r.max);
                PM::ChangeAngularVelocity(p, result[0], result[1], result[2]);
            };
        } else if (name == "turbulentvelocityrandom") {
            // to do
            TurbulentRandom r;
            TurbulentRandom::ReadFromJson(wpj, r);
            Vector3f forward(r.forward.data());
            Vector3f right(r.right.data());
            // pos's random starting point is drawn lazily on first invocation, not here:
            // this factory runs on the scene-parse thread, while WEK_DETERMINISTIC only
            // seeds the render thread's Random engine that later calls the returned
            // closure — drawing eagerly here would silently ignore that seed.
            Vector3f pos { 0.0f, 0.0f, 0.0f };
            bool     posInited = false;
            return [=](Particle& p, double duration) mutable {
                if (! posInited) {
                    pos       = GenRandomVec3({ 0, 0, 0 }, { 10.0f, 10.0f, 10.0f }).cast<float>();
                    posInited = true;
                }
                float speed = Random::get(r.speedmin, r.speedmax);
                if (duration > 10.0f) {
                    pos[0] += speed;
                    duration = 0.0f;
                }
                Vector3f result;
                do {
                    result = algorism::CurlNoise(pos.cast<double>()).cast<float>().normalized();
                    pos += result * 0.005f / r.timescale;
                    duration -= 0.01f;
                } while (duration > 0.01f);
                // limit direction
                {
                    double c     = result.dot(forward) / (result.norm() * forward.norm());
                    float  a     = std::acos(c) / M_PI;
                    float  scale = r.scale / 2.0f;
                    if (a > scale) {
                        auto axis = result.cross(forward).normalized();
                        result    = AngleAxisf((a - a * scale) * M_PI, axis) * result;
                    }
                }
                // offset
                result = AngleAxisf(r.offset, right) * result;
                result *= speed;
                PM::ChangeVelocity(p, result[0], result[1], result[2]);
            };
        } else if (name == "positionoffsetrandom") {
            float distance = 0.0f;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "distance", distance);
            const ParticleControlpoint* cp_data = controlpoints.data();
            usize                       cp_size = controlpoints.size();
            return [=](Particle& p, double) {
                if (distance <= 0.0f) return;
                // Small micro-variation on top of smooth noise curves from mapsequence
                double   r   = distance * 0.02 * std::cbrt(Random::get(0.0, 1.0));
                double   z   = Random::get(-1.0, 1.0);
                double   phi = Random::get(0.0, 2.0 * M_PI);
                double   rxy = std::sqrt(1.0 - z * z);
                Vector3d offset(rxy * std::cos(phi), rxy * std::sin(phi), z);
                offset *= r;
                // Project out the along-line component so offset is perpendicular
                // to the control point line — produces clean zigzag for rope particles
                if (cp_size >= 2) {
                    Vector3d line = cp_data[1].resolved - cp_data[0].resolved;
                    double   len2 = line.squaredNorm();
                    if (len2 > 1e-10) {
                        Vector3d dir = line / std::sqrt(len2);
                        offset -= offset.dot(dir) * dir;
                    }
                }
                PM::Move(p, offset);
            };
        } else if (name == "box") {
            VecRandom r;
            VecRandom::ReadFromJson(wpj, r);
            return [=](Particle& p, double) {
                auto pos = GenRandomVec3(r.min, r.max);
                PM::InitPos(p, pos[0], pos[1], pos[2]);
            };
        } else if (name == "sphere") {
            SingleRandom r;
            SingleRandom::ReadFromJson(wpj, r);
            return [=](Particle& p, double) {
                double radius =
                    algorism::lerp(std::pow(Random::get(0.0, 1.0), 1.0 / 3.0), r.min, r.max);
                double   z   = Random::get(-1.0, 1.0);
                double   phi = Random::get(0.0, 2.0 * M_PI);
                double   rxy = std::sqrt(1.0 - z * z);
                Vector3d pos(rxy * std::cos(phi), rxy * std::sin(phi), z);
                pos *= radius;
                PM::InitPos(p, pos[0], pos[1], pos[2]);
            };
        } else if (name == "remapinitialvalue") {
            std::string input, output, operation;
            float       inMin = 0, inMax = 100;
            // Output ranges are read as vec3 so the "0 0 1" / "1 0 0" colour
            // ramps WE authors survive; a bare number broadcasts to all three
            // channels, so a scalar output reads component 0 either way.
            std::array<float, 3> outMin { 0.0f, 0.0f, 0.0f }, outMax { 1.0f, 1.0f, 1.0f };
            int                  inputCP = 0;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "input", input);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "output", output);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "operation", operation);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "inputrangemin", inMin);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "inputrangemax", inMax);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "outputrangemin", outMin);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "outputrangemax", outMax);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "inputcontrolpoint0", inputCP);
            inputCP = ClampCpIndex(inputCP);

            // Same string vocabulary as the remapvalue operator, decoded once
            // here so the per-spawn body switches on integers.
            const std::string      output_authored = output;
            const std::string_view prefix_op       = stripRemapOperationPrefix(output);
            if (! wpj.contains("operation") && ! prefix_op.empty()) operation = prefix_op;

            const RemapInput  in_kind  = parseRemapInput(input);
            const RemapOutput out_kind = parseRemapOutput(output);
            // parseRemapOperation() answers Multiply for a string it doesn't
            // know, which the operator needs for back-compat.  Here an absent
            // key has always meant "assign" — also what the editor's own
            // operation dropdown defaults to — so only decode what was authored.
            const RemapOperation op_kind =
                operation.empty() ? RemapOperation::SetRemap : parseRemapOperation(operation);

            if (in_kind != RemapInput::DistanceToControlPoint) {
                LOG_INFO("remapinitialvalue: input '%s' is not one this initializer reads "
                         "(distancetocontrolpoint only) — reading 0",
                         input.empty() ? "<absent>" : input.c_str());
            }
            if (out_kind != RemapOutput::Size && out_kind != RemapOutput::Color) {
                // Most instances in WE's shipped assets omit `output`
                // altogether, and nothing WE ships as text says what the editor
                // substitutes for it — guessing would restyle the lightning
                // presets on a hunch.  Name the value instead: an initializer
                // that computes a number and throws it away is otherwise
                // invisible in a journal.
                LOG_INFO("remapinitialvalue: output '%s' is not one this initializer writes "
                         "(size and color) — the remapped value is discarded",
                         output_authored.empty() ? "<absent>" : output_authored.c_str());
                return [](Particle&, double) {};
            }

            const ParticleControlpoint* cp_data = controlpoints.data();
            usize                       cp_size = controlpoints.size();

            return [=](Particle& p, double) {
                double val = 0;
                if (in_kind == RemapInput::DistanceToControlPoint && (usize)inputCP < cp_size) {
                    val = (PM::GetPos(p).cast<double>() - cp_data[inputCP].resolved).norm();
                }
                // Map val from [inMin, inMax] to [outMin, outMax]
                double t =
                    (inMax > inMin) ? std::clamp((val - inMin) / (inMax - inMin), 0.0, 1.0) : 0.0;

                // Init* rather than the plain setters: ParticleSystem calls
                // Reset() on every live particle each tick, restoring size and
                // colour from init.*, so a write that skipped the init copy
                // would be gone before the particle's first draw.
                if (out_kind == RemapOutput::Color) {
                    Vector3d c = p.color.cast<double>();
                    for (int32_t i = 0; i < 3; i++) {
                        double v = algorism::lerp(t, (double)outMin[i], (double)outMax[i]);
                        c[i]     = applyRemapOperation(op_kind, c[i], v, 1.0);
                    }
                    PM::InitColor(p, c[0], c[1], c[2]);
                } else {
                    double v = algorism::lerp(t, (double)outMin[0], (double)outMax[0]);
                    PM::InitSize(p, applyRemapOperation(op_kind, p.size, v, 1.0));
                }
            };
        } else if (name == "mapsequencebetweencontrolpoints") {
            // Field semantics (clamps, defaults, mirror toggle, arc / size-reduction
            // capture) are pinned in src/WPMapSequenceParse.hpp and exercised by
            // test_WPMapSequenceParse.cpp.  The captured params struct is what the
            // closure consumes — keeping the parse separate from the per-spawn maths
            // avoids re-reading the JSON on each emission and lets the test suite hit
            // the parse branch without owning a particle system.
            const auto                  params  = ParseBetweenParams(wpj);
            const u32                   count   = params.count;
            const float                 arcamount = params.arc_amount;
            const float                 size_reduction = params.size_reduction_amount;
            const std::array<float, 3>  arc_dir_arr = params.arc_direction;
            const int                   cpStart = params.cp_start;
            const int                   cpEnd   = params.cp_end;
            const bool                  mirror  = params.mirror;
            const ParticleControlpoint* cp_data = controlpoints.data();
            usize                       cp_size = controlpoints.size();

            auto seq_ptr = std::make_shared<u32>(0);
            // Wall-clock gap detection for periodic emitters.  When the parent subsystem has
            // `maxperiodicdelay > 0` (bursty emission with pauses, e.g. NieR 2B thunderbolt
            // at 1s-on/1s-off), the continuous seq counter doesn't reset between bursts.
            // With mirror=true and count=32, period=62, and batch=32/burst: after the first
            // burst (seq 0..31), the next burst re-enters at seq=32, which maps to idx=30
            // (mid-bolt).  The bolt then appears to "start in the middle".  Detecting a gap
            // in spawn times and resetting seq to 0 makes every burst draw a fresh bolt from
            // CP0 to CP1.
            //
            // Threshold 0.25s is comfortably above the per-particle interval for any rope
            // rate we've seen in the wild (rate=100 → 10ms, rate=10 → 100ms) and below the
            // shortest periodic delay observed (NieR: 1s).
            auto last_spawn_ptr = std::make_shared<std::chrono::steady_clock::time_point>();
            auto has_spawned_ptr = std::make_shared<bool>(false);
            constexpr double kGapResetSec = 0.25;
            // Noise phases for smooth curves — regenerated each emission cycle
            float phase0 = 0, phase1 = 0, phase2 = 0;
            return [=](Particle& p, double) mutable {
                u32& seq = *seq_ptr;
                // Both endpoints must lie inside the CP table.  cp_end may be lower,
                // higher, or equal to cp_start — the engine permits any pair.
                if (cp_size <= (usize)cpStart || cp_size <= (usize)cpEnd || count <= 1) {
                    seq++;
                    return;
                }
                // Detect burst-boundary gap and reset seq.  First spawn just records the
                // timestamp without resetting (seq is already 0).
                auto now = std::chrono::steady_clock::now();
                if (*has_spawned_ptr) {
                    double delta =
                        std::chrono::duration<double>(now - *last_spawn_ptr).count();
                    if (delta > kGapResetSec) {
                        seq = 0;
                    }
                }
                *last_spawn_ptr   = now;
                *has_spawned_ptr  = true;
                u32 idx;
                if (mirror && count > 1) {
                    u32 period = 2 * (count - 1);
                    u32 pos    = seq % period;
                    idx        = pos < count ? pos : period - pos;
                } else {
                    idx = seq % count;
                }
                // New cycle: randomize noise phases so each bolt looks different
                if (idx == 0) {
                    phase0 = Random::get(0.0f, (float)(2.0 * M_PI));
                    phase1 = Random::get(0.0f, (float)(2.0 * M_PI));
                    phase2 = Random::get(0.0f, (float)(2.0 * M_PI));
                }
                float    t       = (float)idx / (float)(count - 1);
                Vector3f cp0     = cp_data[cpStart].resolved.cast<float>();
                Vector3f cp1     = cp_data[cpEnd].resolved.cast<float>();
                Vector3f line    = cp1 - cp0;
                float    lineLen = line.norm();
                Vector3f pathpos = cp0 + t * line;

                // Arc bulge direction.  When the author supplied `arcdirection`
                // (non-zero vec3) the bow follows that vector; otherwise fall
                // back to the screen-plane perpendicular of the CP line so a
                // 2D arrangement still bulges sideways instead of collapsing.
                Vector3f arc_dir(arc_dir_arr[0], arc_dir_arr[1], arc_dir_arr[2]);
                if (arc_dir.squaredNorm() < 1e-6f) {
                    arc_dir = Vector3f(-line.y(), line.x(), 0.0f);
                    if (arc_dir.squaredNorm() < 1e-6f)
                        arc_dir = Vector3f(0, 0, 1.0f);
                }
                arc_dir.normalize();

                // Arc: parabolic bulge along arc_dir, scaled by chord length so
                // the visual amplitude tracks the rope's own size.
                if (std::abs(arcamount) > 1e-6f) {
                    pathpos += arcamount * 4.0f * t * (1.0f - t) * arc_dir * lineLen;
                }

                // Per-particle size reduction along the rope: when the author
                // sets `sizereductionamount` the leading particles stay full
                // size and the trailing particles taper down to (1 - amount)
                // of their original size.  Authored value 0 = no reduction
                // (matches today's behavior).
                if (size_reduction > 1e-6f) {
                    float scale = 1.0f - size_reduction * t;
                    if (scale < 0.0f) scale = 0.0f;
                    PM::MutiplySize(p, static_cast<double>(scale));
                }

                // Smooth noise displacement: sum-of-sinusoids at 3 octaves
                // Creates organic curves instead of zigzag.  Noise rides on
                // the screen-plane perpendicular (independent of arc_dir) so
                // the jitter direction stays stable even when arc_dir aligns
                // with the chord.
                Vector3f noise_perp(-line.y(), line.x(), 0.0f);
                if (noise_perp.squaredNorm() < 1e-6f)
                    noise_perp = Vector3f(0, 0, 1.0f);
                else
                    noise_perp.normalize();
                float amplitude = lineLen * 0.15f;
                float taper     = std::sin(t * (float)M_PI);
                float noise     = std::sin(t * 2.5f * (float)M_PI + phase0) * 0.55f +
                              std::sin(t * 5.7f * (float)M_PI + phase1) * 0.30f +
                              std::sin(t * 11.3f * (float)M_PI + phase2) * 0.15f;
                pathpos += noise_perp * noise * amplitude * taper;

                PM::Move(p, pathpos); // Vector3f-native: skips Vec3d round-trip
                // Explicitly zero velocity — particles are placed, not moving
                PM::InitVelocity(p, 0.0, 0.0, 0.0);
                seq++;
            };
        } else if (name == "hsvcolorrandom") {
            // HSV-space random color picker.  Author specifies hue range
            // (degrees), saturation range, value range; we sample uniformly
            // in each, optionally quantising hue into N discrete buckets,
            // then convert to RGB.  Wraps the hue circle when huemax < huemin
            // (e.g. 350..10 covers 350→0→10 across the 0/360 boundary).
            float huemin { 0.0f }, huemax { 360.0f };
            float satmin { 0.0f }, satmax { 1.0f };
            float valmin { 1.0f }, valmax { 1.0f };
            int   huesteps { 0 };
            GET_JSON_NAME_VALUE_NOWARN(wpj, "huemin", huemin);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "huemax", huemax);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "saturationmin", satmin);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "saturationmax", satmax);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "valuemin", valmin);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "valuemax", valmax);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "huesteps", huesteps);
            float h_range = huemax - huemin;
            if (h_range < 0.0f) h_range += 360.0f;
            const float h_quant = (huesteps >= 1) ? (h_range / (float)huesteps) : 0.0f;
            return [=](Particle& p, double) {
                float h;
                if (h_quant > 0.0f) {
                    int bucket = Random::get(0, std::max(0, huesteps - 1));
                    h = huemin + bucket * h_quant;
                } else {
                    h = huemin + Random::get(0.0f, 1.0f) * h_range;
                }
                float s = satmin + Random::get(0.0f, 1.0f) * std::max(0.0f, satmax - satmin);
                float v = valmin + Random::get(0.0f, 1.0f) * std::max(0.0f, valmax - valmin);
                auto  rgb = wallpaper::HsvToRgb(h, s, v);
                PM::InitColor(p, rgb.x(), rgb.y(), rgb.z());
            };
        } else if (name == "colorlist") {
            // Discrete-palette random pick.  `colors` is an array of
            // "r g b" strings in either 0..1 or 0..255 space (we accept
            // both — values >1 trigger the divide).  Optional HSV jitter
            // adds organic variation on top of the picked base color.
            std::vector<std::array<float, 3>> palette;
            if (wpj.contains("colors") && wpj.at("colors").is_array()) {
                for (const auto& c : wpj.at("colors")) {
                    std::array<float, 3> col { 1.0f, 1.0f, 1.0f };
                    if (c.is_string()) {
                        std::string s = c.get<std::string>();
                        std::replace(s.begin(), s.end(), ',', ' ');
                        std::istringstream iss(s);
                        iss >> col[0] >> col[1] >> col[2];
                    } else if (c.is_array() && c.size() >= 3) {
                        col[0] = c.at(0).get<float>();
                        col[1] = c.at(1).get<float>();
                        col[2] = c.at(2).get<float>();
                    }
                    // Some authors write 0..255 colors here; normalize them.
                    if (col[0] > 1.5f || col[1] > 1.5f || col[2] > 1.5f) {
                        col[0] /= 255.0f; col[1] /= 255.0f; col[2] /= 255.0f;
                    }
                    palette.push_back(col);
                }
            }
            if (palette.empty()) palette.push_back({ 1.0f, 1.0f, 1.0f });
            float huenoise = 0.0f, satnoise = 0.0f, valnoise = 0.0f;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "huenoise", huenoise);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "saturationnoise", satnoise);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "valuenoise", valnoise);
            const bool jitter = (huenoise > 1e-6f) || (satnoise > 1e-6f) || (valnoise > 1e-6f);
            return [palette, huenoise, satnoise, valnoise, jitter](Particle& p, double) {
                int idx = Random::get(0, (int)palette.size() - 1);
                auto& base = palette[idx];
                if (! jitter) {
                    PM::InitColor(p, base[0], base[1], base[2]);
                    return;
                }
                auto hsv = wallpaper::RgbToHsv(base[0], base[1], base[2]);
                hsv.x() += Random::get(-1.0f, 1.0f) * huenoise;
                hsv.y() += Random::get(-1.0f, 1.0f) * satnoise;
                hsv.z() += Random::get(-1.0f, 1.0f) * valnoise;
                auto rgb = wallpaper::HsvToRgb(hsv.x(), hsv.y(), hsv.z());
                PM::InitColor(p, rgb.x(), rgb.y(), rgb.z());
            };
        } else if (name == "inheritcontrolpointvelocity") {
            // Initializer flag: at spawn, add a random fraction of the
            // controlpoint's per-frame velocity to the new particle's
            // initial velocity.  Used by trail particles spawned from a
            // moving CP (mouse-following sparkles inherit mouse motion
            // direction; emitter rooted on a moving spaceline CP inherits
            // the line's drift).
            int   controlpoint = 0;
            float scale_min = 0.0f, scale_max = 1.0f;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "controlpoint", controlpoint);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "min", scale_min);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "max", scale_max);
            controlpoint = ClampCpIndex(controlpoint);
            const ParticleControlpoint* cp_data = controlpoints.data();
            usize                       cp_size = controlpoints.size();
            return [=](Particle& p, double) {
                if ((usize)controlpoint >= cp_size) return;
                Vector3d v = cp_data[controlpoint].velocity;
                float    s = Random::get(scale_min, scale_max);
                PM::ChangeVelocity(p, Vector3d { v * s });
            };
        } else if (name == "inheritinitialvaluefromevent") {
            // Initializer fired on EVENT_FOLLOW / EVENT_SPAWN / EVENT_DEATH children.
            // At spawn, dereferences the parent-event particle (the parent particle
            // whose mark_new / death triggered this child's instance) and snapshots
            // ONE named property into both the child's init and current state, so
            // every newly-spawned child inherits a colour / size / velocity / etc.
            // from the parent that triggered it.  Subsequent operators run normally
            // on top of the inherited value.  No-op when the parent link is missing
            // (STATIC top-level instances) or the parent particle has already died
            // — the child falls through to whatever the prior initializers set
            // rather than zeroing the field, which would yield instant-death or
            // invisible children.
            std::string input;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "input", input);
            return [input](Particle& p, double) {
                const ParticleInstance* inst =
                    particle_spawn_context::CurrentSpawnInstance();
                if (inst == nullptr) return;
                const Particle* parent = inst->GetEventParentParticle();
                if (parent == nullptr) return;
                if (input == "color" || input == "particlecolor") {
                    PM::InitColor(p, parent->color.x(), parent->color.y(), parent->color.z());
                } else if (input == "size" || input == "particlesize") {
                    PM::InitSize(p, parent->size);
                } else if (input == "alpha" || input == "opacity" ||
                           input == "particlealpha") {
                    PM::InitAlpha(p, parent->alpha);
                } else if (input == "velocity" || input == "particlevelocity") {
                    PM::InitVelocity(p, parent->velocity.cast<double>());
                } else if (input == "rotation" || input == "particlerotation") {
                    p.rotation = parent->rotation;
                } else if (input == "lifetime" || input == "particlelifetime") {
                    PM::InitLifetime(p, parent->lifetime);
                }
            };
        } else if (name == "mapsequencearoundcontrolpoint") {
            const auto                  params = ParseAroundParams(wpj);
            const u32                   count  = params.count;
            const int                   cp_id  = params.cp;
            const std::array<float, 3>  axis   = params.axis;

            LOG_INFO("mapsequencearoundcontrolpoint: count=%u axis=(%.1f,%.1f,%.1f) cp=%d",
                     count,
                     axis[0],
                     axis[1],
                     axis[2],
                     cp_id);

            const ParticleControlpoint* cp_data = controlpoints.data();
            usize                       cp_size = controlpoints.size();
            auto                        seq_ptr = std::make_shared<u32>(0);

            return [=](Particle& p, double) mutable {
                u32&  seq   = *seq_ptr;
                u32   idx   = seq % count;
                float angle = (float)idx / (float)count * 2.0f * (float)M_PI;

                Vector3f cp_offset(0, 0, 0);
                if ((usize)cp_id < cp_size) {
                    cp_offset = cp_data[cp_id].resolved.cast<float>();
                }

                Vector3f pos = cp_offset +
                               Vector3f(axis[0] * std::cos(angle), axis[1] * std::sin(angle), 0.0f);

                PM::Move(p, pos); // Vector3f-native: skips Vec3d round-trip
                // Explicitly zero velocity — particles are placed, not moving
                PM::InitVelocity(p, 0.0, 0.0, 0.0);
                seq++;
            };
        }
    } while (false);
    return [](Particle&, double) {
    };
}

ParticleInitOp WPParticleParser::genOverrideInitOp(const wpscene::ParticleInstanceoverride& over) {
    return [=](Particle& p, double) {
        // instanceoverride.lifetime is a uniform multiplier on the preset's
        // randomized lifetime — same semantic across every renderer kind in
        // the runtime.  Default 1.0 makes an absent JSON entry a no-op.
        if (over.enabled) {
            PM::ApplyLifetimeOverride(p, over.lifetime);
        }
        PM::MutiplyInitAlpha(p, over.alpha);
        PM::MutiplyInitSize(p, over.size);
        PM::MutiplyVelocity(p, over.speed);
        PM::ApplyColorOverride(
            p, over.overColor, over.color, over.overColorn, over.colorn);
        // Brightness multiplies particle color (e.g. 5.0 for lightning glow).  For additive
        // blending with many overlapping sprites the raw `color * brightness` accumulates
        // aggressively in the HDR buffer — stacking 10 sprites with brightness=5 peaks at
        // ~5.0, which the FinPass tonemap `1 - exp(-hdr)` rounds to ~0.993 (near-white, hue
        // lost).  Compensate by reducing alpha by sqrt(brightness) so per-sprite
        // contribution scales with sqrt instead of linearly.  Preserves the artist's "this
        // should be brighter" intent (still boosts into HDR) but prevents the additive
        // stacking from saturating to white, retaining the blue tinge the colorn was
        // meant to convey.  Fixes NieR 2B thunderbolt_glow appearing as white blobs piled
        // at control points.
        if (over.brightness != 1.0f) {
            PM::MutiplyInitColor(p, over.brightness, over.brightness, over.brightness);
            if (over.brightness > 1.0f) {
                PM::MutiplyInitAlpha(p, 1.0f / std::sqrt(over.brightness));
            }
        }
    };
}
double FadeValueChange(float life, float start, float end, float startValue,
                       float endValue) noexcept {
    if (life <= start)
        return startValue;
    else if (life > end)
        return endValue;
    else {
        double pass = (life - start) / (end - start);
        return algorism::lerp(pass, startValue, endValue);
    }
}

struct ValueChange {
    float starttime { 0 };
    float endtime { 1.0f };
    float startvalue { 1.0f };
    float endvalue { 0.0f };

    static auto ReadFromJson(const nlohmann::json& j) {
        ValueChange v;
        GET_JSON_NAME_VALUE_NOWARN(j, "starttime", v.starttime);
        GET_JSON_NAME_VALUE_NOWARN(j, "endtime", v.endtime);
        GET_JSON_NAME_VALUE_NOWARN(j, "startvalue", v.startvalue);
        GET_JSON_NAME_VALUE_NOWARN(j, "endvalue", v.endvalue);
        return v;
    }
};
double FadeValueChange(float life, const ValueChange& v) noexcept {
    return FadeValueChange(life, v.starttime, v.endtime, v.startvalue, v.endvalue);
}

struct VecChange {
    float                starttime { 0 };
    float                endtime { 1.0f };
    std::array<float, 3> startvalue { 0.0f, 0.0f, 0.0f };
    std::array<float, 3> endvalue { 0.0f, 0.0f, 0.0f };

    static auto ReadFromJson(const nlohmann::json& j) {
        VecChange v;
        GET_JSON_NAME_VALUE_NOWARN(j, "starttime", v.starttime);
        GET_JSON_NAME_VALUE_NOWARN(j, "endtime", v.endtime);
        GET_JSON_NAME_VALUE_NOWARN(j, "startvalue", v.startvalue);
        GET_JSON_NAME_VALUE_NOWARN(j, "endvalue", v.endvalue);
        return v;
    }
};

struct FrequencyValue {
    std::array<float, 3> mask { 1.0f, 1.0f, 0.0f };

    float frequencymin { 0.0f };
    float frequencymax { 10.0f };
    float scalemin { 0.0f };
    float scalemax { 1.0f };
    float phasemin { 0.0f };
    float phasemax { static_cast<float>(2 * M_PI) };

    struct StorageRandom {
        bool  reset { true };
        float frequency { 0.0f };
        float scale { 1.0f };
        float phase { 0.0f };
    };

    std::vector<StorageRandom> storage;

    static auto ReadFromJson(const nlohmann::json& j, std::string_view name) {
        FrequencyValue v;
        if (name == "oscillatesize") {
            v.scalemin = 0.8f;
            v.scalemax = 1.2f;
        } else if (name == "oscillateposition") {
            v.frequencymax = 5.0f;
        }
        GET_JSON_NAME_VALUE_NOWARN(j, "frequencymin", v.frequencymin);
        GET_JSON_NAME_VALUE_NOWARN(j, "frequencymax", v.frequencymax);
        if (v.frequencymax == 0.0f) v.frequencymax = v.frequencymin;
        GET_JSON_NAME_VALUE_NOWARN(j, "scalemin", v.scalemin);
        GET_JSON_NAME_VALUE_NOWARN(j, "scalemax", v.scalemax);
        GET_JSON_NAME_VALUE_NOWARN(j, "phasemin", v.phasemin);
        GET_JSON_NAME_VALUE_NOWARN(j, "phasemax", v.phasemax);
        // Collapse a degenerate or inverted window so GenFrequency can call
        // Random::get(phasemin, phasemax) without violating its min < max
        // invariant.  Mirrors the frequencymax pattern five lines above.
        if (v.phasemax <= v.phasemin) v.phasemax = v.phasemin;
        GET_JSON_NAME_VALUE_NOWARN(j, "mask", v.mask);
        return v;
    };
    inline void CheckAndResize(size_t s) {
        if (storage.size() < s) storage.resize(2 * s, StorageRandom {});
    }
    inline void GenFrequency(Particle& p, uint32_t index) {
        // operator[] (not .at) — every per-particle call site is preceded by
        // CheckAndResize(particles.size()) at the operator factory's lambda
        // (oscillatealpha/size/position).  Bounds check is dead in release;
        // the debug assert catches a future regression.
        assert(index < storage.size());
        auto& st = storage[index];
        if (! PM::LifetimeOk(p)) st.reset = true;
        if (st.reset) {
            st.frequency = Random::get(frequencymin, frequencymax);
            st.scale     = Random::get(scalemin, scalemax);
            // Phase ∈ [phasemin, phasemax].  No +2π — the old code widened
            // narrow user-authored windows (e.g., phasemin=0/phasemax=0.1
            // for "nearly synchronized") by a fixed 2π, silently destroying
            // the tight-sync semantics.  Default 0..2π is preserved by
            // cos/sin periodicity, so the bug was invisible until a user
            // authored a narrow window.
            if (phasemax <= phasemin) {
                st.phase = phasemin; // degenerate or inverted: all particles share phase
            } else {
                st.phase = (float)Random::get((double)phasemin, (double)phasemax);
            }
            st.reset = false;
        }
    }
    inline double GetScale(uint32_t index, double time) {
        assert(index < storage.size());
        const auto& st = storage[index];
        double      f  = st.frequency / (2.0f * M_PI);
        double      w  = 2.0f * M_PI * f;
        return algorism::lerp((std::cos(w * time + st.phase) + 1.0f) * 0.5f, scalemin, scalemax);
    }
    inline double GetMove(uint32_t index, double time, double timePass) {
        assert(index < storage.size());
        const auto& st = storage[index];
        double      f  = st.frequency / (2.0f * M_PI);
        double      w  = 2.0f * M_PI * f;
        return -1.0f * st.scale * w * std::sin(w * time + st.phase) * timePass;
    }
};

struct Turbulence {
    // the minimum time offset of the noise field for a particle.
    float phasemin { 0 };
    // the maximum time offset of the noise field for a particle.
    float phasemax { 0 };
    // the minimum velocity applied to particles.
    float speedmin { 500.0f };
    // the maximum velocity applied to particles.
    float speedmax { 1000.0f };
    // how fast the noise field changes shape.
    float timescale { 20.0f };

    float scale { 0.01f };

    std::array<int32_t, 3> mask { 1, 1, 0 };

    static auto ReadFromJson(const nlohmann::json& j) {
        Turbulence v;
        GET_JSON_NAME_VALUE_NOWARN(j, "phasemin", v.phasemin);
        GET_JSON_NAME_VALUE_NOWARN(j, "phasemax", v.phasemax);
        GET_JSON_NAME_VALUE_NOWARN(j, "speedmin", v.speedmin);
        GET_JSON_NAME_VALUE_NOWARN(j, "speedmax", v.speedmax);
        GET_JSON_NAME_VALUE_NOWARN(j, "timescale", v.timescale);
        GET_JSON_NAME_VALUE_NOWARN(j, "mask", v.mask);
        GET_JSON_NAME_VALUE_NOWARN(j, "scale", v.scale);
        return v;
    };
};

struct Vortex {
    enum class FlagEnum
    {
        infinit_axis = 0, // 1
    };
    using EFlags = BitFlags<FlagEnum>;

    i32 controlpoint { 0 };

    // anything below this distance receives force multiplied with speed inner.
    float distanceinner { 500.0f };
    // anything above this distance receives force multiplied with speed outer.
    float distanceouter { 650.0f };
    // amount of force applied to inner ring.
    float speedinner { 2500.0f };
    // amount of force applied to outer ring.
    float speedouter { 0 };

    EFlags flags { 0 };

    // positional offset from the center of the control point.
    std::array<float, 3> offset { 0.0f, 0.0f, 0.0f };

    // the axis to rotate around.
    std::array<float, 3> axis { 0.0f, 0.0f, 1.0f };

    static auto ReadFromJson(const nlohmann::json& j) {
        Vortex v;
        GET_JSON_NAME_VALUE_NOWARN(j, "controlpoint", v.controlpoint);
        if (v.controlpoint >= 8) LOG_ERROR("wrong contropoint index %d", v.controlpoint);
        v.controlpoint %= 8;

        GET_JSON_NAME_VALUE_NOWARN(j, "distanceinner", v.distanceinner);
        GET_JSON_NAME_VALUE_NOWARN(j, "distanceouter", v.distanceouter);
        GET_JSON_NAME_VALUE_NOWARN(j, "speedinner", v.speedinner);
        GET_JSON_NAME_VALUE_NOWARN(j, "speedouter", v.speedouter);

        i32 _flags { 0 };
        GET_JSON_NAME_VALUE_NOWARN(j, "flags", _flags);
        v.flags = EFlags(_flags);

        GET_JSON_NAME_VALUE_NOWARN(j, "offset", v.offset);
        GET_JSON_NAME_VALUE_NOWARN(j, "axis", v.axis);

        return v;
    };
};

struct ControlPointForce {
    i32 controlpoint { 0 };

    // how strongly the control point attracts or repels.
    float scale { 512.0f };
    // the maximum distance between particle and control point where the force takes effect.
    float threshold { 512.0f };

    // positional offset from the center of the control point.
    std::array<float, 3> origin { 0.0f, 0.0f, 0.0f };

    static auto ReadFromJson(const nlohmann::json& j) {
        ControlPointForce v;
        GET_JSON_NAME_VALUE_NOWARN(j, "controlpoint", v.controlpoint);
        if (v.controlpoint >= 8) LOG_ERROR("wrong contropoint index %d", v.controlpoint);
        v.controlpoint %= 8;

        GET_JSON_NAME_VALUE_NOWARN(j, "scale", v.scale);
        GET_JSON_NAME_VALUE_NOWARN(j, "threadhold", v.threshold);
        GET_JSON_NAME_VALUE_NOWARN(j, "threshold", v.threshold);

        GET_JSON_NAME_VALUE_NOWARN(j, "offset", v.origin);
        return v;
    };
};

ParticleOperatorOp
WPParticleParser::genParticleOperatorOp(const nlohmann::json&                    wpj,
                                        const wpscene::ParticleInstanceoverride& over) {
    do {
        if (! wpj.contains("name")) break;
        std::string name;
        GET_JSON_NAME_VALUE(wpj, "name", name);
        if (name == "movement") {
            float drag { 0.0f };

            std::array<float, 3> gravity { 0, 0, 0 };
            GET_JSON_NAME_VALUE_NOWARN(wpj, "drag", drag);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "gravity", gravity);
            Vector3d vecG = Vector3f(gravity.data()).cast<double>();
            double   spd  = over.speed;
            BlendWindow bw = BlendWindow::FromJson(wpj);
            return [=](const ParticleInfo& info) {
                for (auto& p : info.particles) {
                    // Gravity scaled by speed override; lifetime blend tapers
                    // gravity in/out so authors can ease an upward "lift" from
                    // a gust of wind without the discontinuity of a sharp on /
                    // off boundary.  At factor=1 the operator runs as before.
                    const double f = bw.Factor(p);
                    PM::Accelerate(p, vecG * spd * f, info.time_pass);
                    PM::MoveByTime(p, info.time_pass);
                    // Multiplicative drag: velocity *= (1 - drag * dt).  Drag
                    // is also blended — at factor=0 the particle keeps its
                    // current velocity untouched.
                    if (drag > 0.0f) {
                        double factor = std::max(0.0, 1.0 - drag * f * info.time_pass);
                        PM::MutiplyVelocity(p, factor);
                    }
                }
            };
        } else if (name == "angularmovement") {
            float                drag { 0.0f };
            std::array<float, 3> force { 0, 0, 0 };
            GET_JSON_NAME_VALUE_NOWARN(wpj, "drag", drag);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "force", force);
            Vector3d vecF = Vector3f(force.data()).cast<double>();
            BlendWindow bw = BlendWindow::FromJson(wpj);
            return [=](const ParticleInfo& info) {
                for (auto& p : info.particles) {
                    const double f = bw.Factor(p);
                    PM::AngularAccelerate(p, vecF * f, info.time_pass);
                    PM::RotateByTime(p, info.time_pass);
                    // Drag damps the SPIN, not the angle: angularVelocity *=
                    // (1 - drag * dt), the rotational twin of the linear drag
                    // above.  Applying it to the rotation instead turns drag
                    // into a restoring force and the sprite rocks about its
                    // start angle for its whole life rather than coasting to
                    // rest.  Blended like the force, so factor=0 leaves the
                    // spin untouched.
                    if (drag > 0.0f) {
                        double factor = std::max(0.0, 1.0 - drag * f * info.time_pass);
                        PM::MutiplyAngularVelocity(p, factor);
                    }
                }
            };
        } else if (name == "sizechange") {
            auto vc = ValueChange::ReadFromJson(wpj);
            return [vc](const ParticleInfo& info) {
                for (auto& p : info.particles)
                    PM::MutiplySize(p, FadeValueChange(PM::LifetimePos(p), vc));
            };

        } else if (name == "alphafade") {
            // fadeintime / fadeouttime are FRACTION-OF-LIFETIME thresholds on
            // normalised age (age01 = age/lifetime):
            //   fadeintime  = age01 at which fade-in ENDS (alpha reaches 1.0)
            //   fadeouttime = age01 at which fade-out STARTS (alpha leaves 1.0)
            // Defaults 0.5 / 0.5 → tent profile (instantaneous peak at midlife).
            // The applier compares thresholds directly against age01 with no
            // division by lifetime — value-at-face semantic.
            float fadeintime { 0.5f }, fadeouttime { 0.5f };
            GET_JSON_NAME_VALUE_NOWARN(wpj, "fadeintime", fadeintime);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "fadeouttime", fadeouttime);
            return [fadeintime, fadeouttime](const ParticleInfo& info) {
                for (auto& p : info.particles) {
                    if (p.init.lifetime <= 1e-6f) continue;
                    const float age01 = (float)PM::LifetimePos(p);
                    float       a     = 1.0f;
                    if (age01 < fadeintime) {
                        a = (fadeintime > 1e-6f) ? age01 / fadeintime : 1.0f;
                    } else if (age01 > fadeouttime) {
                        a = (fadeouttime < 1.0f - 1e-6f)
                                ? (1.0f - age01) / (1.0f - fadeouttime)
                                : 1.0f;
                    }
                    PM::MutiplyAlpha(p, a);
                }
            };
        } else if (name == "alphachange") {
            auto vc = ValueChange::ReadFromJson(wpj);
            return [vc](const ParticleInfo& info) {
                for (auto& p : info.particles) {
                    PM::MutiplyAlpha(p, FadeValueChange(PM::LifetimePos(p), vc));
                }
            };
        } else if (name == "colorchange") {
            auto vc = VecChange::ReadFromJson(wpj);
            return [vc](const ParticleInfo& info) {
                for (auto& p : info.particles) {
                    auto     life = PM::LifetimePos(p);
                    Vector3f result;
                    for (uint i = 0; i < 3; i++)
                        result[i] = FadeValueChange(
                            life, vc.starttime, vc.endtime, vc.startvalue[i], vc.endvalue[i]);
                    PM::MutiplyColor(p, result[0], result[1], result[2]);
                }
            };
        } else if (name == "oscillatealpha") {
            FrequencyValue fv = FrequencyValue::ReadFromJson(wpj, name);
            return [fv](const ParticleInfo& info) mutable {
                fv.CheckAndResize(info.particles.size());
                for (uint i = 0; i < info.particles.size(); i++) {
                    auto& p = info.particles[i];
                    fv.GenFrequency(p, i);
                    PM::MutiplyAlpha(p, fv.GetScale(i, PM::LifetimePassed(p)));
                }
            };
        } else if (name == "oscillatesize") {
            FrequencyValue fv = FrequencyValue::ReadFromJson(wpj, name);
            return [fv](const ParticleInfo& info) mutable {
                fv.CheckAndResize(info.particles.size());
                for (uint i = 0; i < info.particles.size(); i++) {
                    auto& p = info.particles[i];
                    fv.GenFrequency(p, i);
                    PM::MutiplySize(p, fv.GetScale(i, PM::LifetimePassed(p)));
                }
            };

        } else if (name == "oscillateposition") {
            FrequencyValue                fvx = FrequencyValue::ReadFromJson(wpj, name);
            std::array<FrequencyValue, 3> fxp = { fvx, fvx, fvx };
            return [=](const ParticleInfo& info) mutable {
                for (auto& f : fxp) f.CheckAndResize(info.particles.size());
                for (uint i = 0; i < info.particles.size(); i++) {
                    auto&    p = info.particles[i];
                    Vector3d del { Vector3d::Zero() };
                    auto     time = PM::LifetimePassed(p);
                    for (uint d = 0; d < 3; d++) {
                        if (fxp[0].mask[d] < 0.01) continue;
                        fxp[d].GenFrequency(p, i);
                        del[d] = fxp[d].GetMove(i, time, info.time_pass);
                    }

                    PM::Move(p, del);
                }
            };
        } else if (name == "turbulence") {
            Turbulence  tur = Turbulence::ReadFromJson(wpj);
            BlendWindow bw  = BlendWindow::FromJson(wpj);
            // phase/speed are drawn lazily on first invocation, not here: this factory
            // runs on the scene-parse thread, while WEK_DETERMINISTIC only seeds the
            // render thread's Random engine (SceneWallpaper.cpp) that later calls the
            // returned closure — drawing eagerly here would silently ignore that seed.
            bool   inited = false;
            double phase  = 0.0;
            double speed  = 0.0;

            return [=](const ParticleInfo& info) mutable {
                if (! inited) {
                    phase  = Random::get(tur.phasemin, tur.phasemax);
                    speed  = Random::get(tur.speedmin, tur.speedmax);
                    inited = true;
                }
                double noiseRate  = std::abs(tur.timescale * tur.scale * 2.0) * info.time_pass;
                bool   incoherent = noiseRate > 1.0;

                for (auto& p : info.particles) {
                    Vector3d pos    = PM::GetPos(p).cast<double>();
                    double   factor = speed * bw.Factor(p);
                    if (incoherent) {
                        // High-frequency spatial noise so adjacent rope particles
                        // jitter independently (not uniformly).  Time evolves slowly
                        // so the crackle pattern drifts rather than flickering.
                        Vector3d samplePos = pos * tur.scale * 20.0;
                        samplePos.x() += phase + info.time * tur.scale * 2.0;
                        Vector3d result = algorism::CurlNoise(samplePos).normalized();
                        for (usize i = 0; i < 3; i++) {
                            if (tur.mask[i] == 0) result[i] = 0;
                        }
                        PM::Move(p, Vector3d { result * factor * info.time_pass * 0.3 });
                    } else {
                        pos.x() += phase + tur.timescale * info.time;
                        Vector3d result =
                            speed * algorism::CurlNoise(pos * tur.scale * 2).normalized();
                        for (usize i = 0; i < 3; i++) {
                            if (tur.mask[i] == 0) result[i] = 0;
                        }
                        PM::Accelerate(p, result * factor, info.time_pass);
                    }
                }
            };
        } else if (name == "vortex") {
            Vortex v = Vortex::ReadFromJson(wpj);
            BlendWindow bw = BlendWindow::FromJson(wpj);
            return [=](const ParticleInfo& info) {
                Vector3d offset = info.controlpoints[v.controlpoint].resolved +
                                  (Vector3f { v.offset.data() }).cast<double>();
                Vector3d axis    = (Vector3f { v.axis.data() }).cast<double>();
                double   dis_mid = v.distanceouter - v.distanceinner + 0.1f;

                for (auto& p : info.particles) {
                    const double f = bw.Factor(p);
                    Vector3d pos      = p.position.cast<double>();
                    Vector3d direct   = -axis.cross(pos).normalized();
                    double   distance = (pos - offset).norm();
                    if (dis_mid < 0 || distance < v.distanceinner) {
                        PM::Accelerate(p, direct * v.speedinner * f, info.time_pass);
                    }
                    if (distance > v.distanceouter) {
                        PM::Accelerate(p, direct * v.speedouter * f, info.time_pass);
                    } else if (distance > v.distanceinner) {
                        double t = (distance - v.distanceinner) / dis_mid;
                        PM::Accelerate(p,
                                       direct * algorism::lerp(t, v.speedinner, v.speedouter) * f,
                                       info.time_pass);
                    }
                }
            };
        } else if (name == "vortex_v2") {
            Vortex v                = Vortex::ReadFromJson(wpj);
            float  ringradius       = 0.0f;
            float  ringwidth        = 0.0f;
            float  ringpulldistance = 0.0f;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "ringradius", ringradius);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "ringwidth", ringwidth);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "ringpulldistance", ringpulldistance);
            bool use_rotation = v.flags[1]; // flags & 2: direct rotation mode
            LOG_INFO("particle operator vortex_v2: speedinner=%.1f speedouter=%.1f "
                     "distinner=%.1f distouter=%.1f ringradius=%.1f rotation=%d",
                     v.speedinner,
                     v.speedouter,
                     v.distanceinner,
                     v.distanceouter,
                     ringradius,
                     (int)use_rotation);
            return [=](const ParticleInfo& info) {
                Vector3d offset = info.controlpoints[v.controlpoint].resolved +
                                  (Vector3f { v.offset.data() }).cast<double>();
                Vector3d axis    = (Vector3f { v.axis.data() }).cast<double>().normalized();
                double   dis_mid = v.distanceouter - v.distanceinner + 0.1f;

                for (auto& p : info.particles) {
                    if (! PM::LifetimeOk(p)) continue;

                    Vector3d pos      = p.position.cast<double>();
                    Vector3d radial   = pos - offset;
                    double   distance = radial.norm();

                    // Determine speed based on distance zone
                    double speed;
                    if (dis_mid < 0 || distance < v.distanceinner) {
                        speed = v.speedinner;
                    } else if (distance > v.distanceouter) {
                        speed = v.speedouter;
                    } else {
                        double t = (distance - v.distanceinner) / dis_mid;
                        speed    = algorism::lerp(t, v.speedinner, v.speedouter);
                    }

                    if (use_rotation && distance > 0.001) {
                        // Direct rotation: rotate position around axis (Rodrigues').
                        // Preserves orbital radius while movement operator's drag
                        // naturally dampens the initial radial velocity from the emitter,
                        // giving a gentle outward drift for a softer ring appearance.
                        double   angle   = (speed / distance) * info.time_pass;
                        Vector3d rotated = radial * std::cos(angle) +
                                           axis.cross(radial) * std::sin(angle) +
                                           axis * axis.dot(radial) * (1.0 - std::cos(angle));
                        p.position = (offset + rotated).cast<float>();
                        // Zero velocity — rotation handles orbital motion directly,
                        // so the emitter's initial velocity is not needed.
                        p.velocity = Eigen::Vector3f::Zero();
                    } else {
                        // Acceleration mode (original vortex behavior)
                        Vector3d direct = axis.cross(radial).normalized();
                        PM::Accelerate(p, direct * speed, info.time_pass);
                    }

                    // Ring pull: attract particles toward target ring radius
                    if (ringradius > 0 && distance > 0.001) {
                        double   radiusDiff = ringradius - distance;
                        Vector3d radialDir  = radial / distance;
                        if (std::abs(radiusDiff) > ringwidth) {
                            double sign = radiusDiff > 0 ? 1.0 : -1.0;
                            PM::Accelerate(p, radialDir * ringpulldistance * sign, info.time_pass);
                        }
                    }
                }
            };
        } else if (name == "maintaindistancebetweencontrolpoints") {
            // Clamp particles that drift past the control point endpoints.
            // The perpendicular offset (zigzag) from positionoffsetrandom/turbulence
            // is fully preserved; only the along-line component is clamped.
            return [=](const ParticleInfo& info) {
                if (info.controlpoints.size() < 2) return;
                Vector3d cp0  = info.controlpoints[0].resolved;
                Vector3d cp1  = info.controlpoints[1].resolved;
                Vector3d line = cp1 - cp0;
                double   len2 = line.squaredNorm();
                if (len2 < 1e-10) return;

                for (auto& p : info.particles) {
                    if (! PM::LifetimeOk(p)) continue;
                    Vector3d pos   = PM::GetPos(p).cast<double>();
                    double   projT = (pos - cp0).dot(line) / len2;
                    if (projT < 0.0 || projT > 1.0) {
                        double   clampedT = std::clamp(projT, 0.0, 1.0);
                        Vector3d projPt   = cp0 + projT * line;
                        Vector3d clampPt  = cp0 + clampedT * line;
                        PM::Move(p, Vector3d { clampPt - projPt });
                    }
                }
            };
        } else if (name == "reducemovementnearcontrolpoint") {
            i32   controlpoint   = 0;
            float distanceinner  = 0.0f;
            float distanceouter  = 100.0f;
            float reductioninner = 1.0f;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "controlpoint", controlpoint);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "distanceinner", distanceinner);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "distanceouter", distanceouter);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "reductioninner", reductioninner);
            controlpoint = std::clamp(controlpoint, 0, 7);

            return [=](const ParticleInfo& info) {
                if ((usize)controlpoint >= info.controlpoints.size()) return;
                Vector3d cpPos = info.controlpoints[controlpoint].resolved;

                for (auto& p : info.particles) {
                    if (! PM::LifetimeOk(p)) continue;
                    double dist = (PM::GetPos(p).cast<double>() - cpPos).norm();
                    if (dist >= distanceouter) continue;

                    double reduction;
                    if (dist <= distanceinner) {
                        reduction = reductioninner;
                    } else {
                        double t  = (dist - distanceinner) / (distanceouter - distanceinner);
                        reduction = algorism::lerp(t, (double)reductioninner, 0.0);
                    }
                    double factor = 1.0 / (1.0 + reduction * info.time_pass);
                    PM::MutiplyVelocity(p, factor);
                }
            };
        } else if (name == "remapvalue") {
            // Universal mapping operator.  Reads a scalar input (system time,
            // particle lifetime/velocity/size/etc., or a control-point property),
            // normalises it into [0, 1] via inputrangemin/max, applies a
            // transform function, scales into outputrangemin/max, and writes
            // the result onto an output property using set / add / multiply.
            //
            // Legacy authoring (input only the per-life "opacity" / "size"
            // outputs with no input/output range) still works — the missing
            // ranges default to [0, 1] which is a no-op rescale, and the
            // simple outputs are still recognised.
            std::string operation { "multiply" };
            std::string input, output, transformfunction { "linear" };
            std::string inputcomponent { "magnitude" };
            std::string outputcomponent { "magnitude" };
            float       transforminputscale = 1.0f;
            int         transformoctaves   = 1;
            float       inMin = 0.0f, inMax = 1.0f;
            float       outMin = 0.0f, outMax = 1.0f;
            int         inputCP0 = 0, outputCP0 = 0;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "operation", operation);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "input", input);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "output", output);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "transformfunction", transformfunction);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "transforminputscale", transforminputscale);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "transformoctaves", transformoctaves);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "inputcomponent", inputcomponent);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "outputcomponent", outputcomponent);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "inputrangemin", inMin);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "inputrangemax", inMax);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "outputrangemin", outMin);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "outputrangemax", outMax);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "inputcontrolpoint0", inputCP0);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "outputcontrolpoint0", outputCP0);
            if (transformoctaves < 1) transformoctaves = 1;
            if (transformoctaves > 8) transformoctaves = 8;

            // Strip operation-prefix sugar from the output string regardless
            // of whether `operation` was authored — author intent for the
            // (operation, output) tuple lives in two places that need to be
            // kept consistent.  Only update the `operation` capture when no
            // explicit key was authored, so a scene shipping both
            // `output: "setvelocity"` AND `operation: "multiply"` keeps its
            // explicit operation.  Short-form output names ("velocity",
            // "color", ...) are resolved by parseRemapOutput below.
            const bool             operation_explicit = wpj.contains("operation");
            const std::string      output_authored    = output;
            const std::string_view prefix_op          = stripRemapOperationPrefix(output);
            if (! operation_explicit && ! prefix_op.empty()) operation = prefix_op;
            inputCP0  = ClampCpIndex(inputCP0);
            outputCP0 = ClampCpIndex(outputCP0);
            BlendWindow bw = BlendWindow::FromJson(wpj);

            // Decode the never-changing dispatch strings to enums ONCE here,
            // outside the returned per-particle lambda, so the inner loop
            // switches on integers instead of running std::string == ladders
            // for every particle every frame.  Resolved AFTER the prefix-sugar
            // / short-form normalisation above so the aliases are already
            // canonicalised (e.g. setvelocity -> output particlevelocity + set).
            //
            // The component reduction (formerly the per-particle reduce()
            // lambda) is now reduceComponent(vec, in_comp).  The source enum
            // lists 8 reductions: { all, x, y, z, sum, average, max, min } —
            // `all` only makes sense on the output side as the scalar-broadcast
            // indicator, so on the input side `all` is treated as magnitude
            // (the natural "use the whole vector" scalar projection).  The
            // legacy aliases `magnitude`, `w`, `x+y` from earlier shipping are
            // kept for back-compat: existing scenes that authored `magnitude`
            // continue to work, and `w` (out-of-range index, source has no
            // fourth component) returns 0.
            const RemapInput     in_kind  = parseRemapInput(input);
            const RemapTransform tx_kind  = parseRemapTransform(transformfunction);
            const RemapOperation op_kind  = parseRemapOperation(operation);
            const RemapOutput    out_kind = parseRemapOutput(output);
            const RemapComponent in_comp  = parseRemapComponent(inputcomponent);
            const RemapComponent out_comp = parseRemapComponent(outputcomponent);

            if (out_kind == RemapOutput::Unhandled) {
                // Writing a particle position back into world space would need
                // a pending-position queue we don't have.  Name the value here
                // — a silent no-op leaves nothing to find in a journal — and
                // skip the per-frame maths, since every input read in the loop
                // below is side-effect free and the result has nowhere to go.
                LOG_INFO("remapvalue: output '%s' is not one this operator writes "
                         "— the remapped value is discarded",
                         output_authored.empty() ? "<absent>" : output_authored.c_str());
                return [](const ParticleInfo&) {};
            }

            return [in_kind,
                    tx_kind,
                    op_kind,
                    out_kind,
                    in_comp,
                    out_comp,
                    inMin,
                    inMax,
                    outMin,
                    outMax,
                    transforminputscale,
                    transformoctaves,
                    inputCP0,
                    outputCP0,
                    bw](const ParticleInfo& info) {
                const double in_span = (double)(inMax - inMin);
                const double in_inv  = std::abs(in_span) > 1e-9 ? 1.0 / in_span : 0.0;

                for (auto& p : info.particles) {
                    if (! PM::LifetimeOk(p)) continue;

                    // 1) Read the raw input as a scalar.
                    double raw = 0.0;
                    switch (in_kind) {
                    case RemapInput::ParticleSystemTime: raw = info.time; break;
                    case RemapInput::ParticleLifetime: raw = PM::LifetimePos(p); break;
                    case RemapInput::ParticleVelocity:
                        raw = reduceComponent(p.velocity.cast<double>(), in_comp);
                        break;
                    case RemapInput::ParticlePosition:
                        raw = reduceComponent(p.position.cast<double>(), in_comp);
                        break;
                    case RemapInput::ParticleRotation:
                        raw = reduceComponent(p.rotation.cast<double>(), in_comp);
                        break;
                    case RemapInput::ParticleAngularVelocity:
                        raw = reduceComponent(p.angularVelocity.cast<double>(), in_comp);
                        break;
                    case RemapInput::ParticleColor:
                        raw = reduceComponent(p.color.cast<double>(), in_comp);
                        break;
                    case RemapInput::ParticleSize: raw = p.size; break;
                    case RemapInput::ParticleAlpha: raw = p.alpha; break;
                    case RemapInput::Speed:
                        // Source-enum variant of particlevelocity that always
                        // takes the magnitude.  Aliased here regardless of
                        // inputcomponent so authors get a scalar speed.
                        raw = p.velocity.cast<double>().norm();
                        break;
                    case RemapInput::AngularSpeed:
                        raw = p.angularVelocity.cast<double>().norm();
                        break;
                    case RemapInput::MaxLifetime: raw = p.init.lifetime; break;
                    case RemapInput::Runtime:
                        // `runtime` and `layertime` are distinct in the source
                        // enum but both resolve to "scene wall-clock since
                        // start" for our purposes — neither layer-local time
                        // nor a separate runtime clock is plumbed into
                        // ParticleInfo, so the subsystem time approximates
                        // both.  When a wallpaper appears that distinguishes
                        // them this branch is the place to split.
                        raw = info.time;
                        break;
                    case RemapInput::TimeOfDay: {
                        // Local time as a fraction of a day — useful for
                        // wallpapers that subtly drift colour or particle
                        // density with the system clock.
                        const std::time_t now = std::time(nullptr);
                        std::tm           lt {};
#ifdef _WIN32
                        localtime_s(&lt, &now);
#else
                        localtime_r(&now, &lt);
#endif
                        raw = (lt.tm_hour * 3600.0 + lt.tm_min * 60.0 + lt.tm_sec) / 86400.0;
                        break;
                    }
                    case RemapInput::ControlPoint:
                        if ((usize)inputCP0 < info.controlpoints.size())
                            raw = reduceComponent(info.controlpoints[inputCP0].resolved, in_comp);
                        break;
                    case RemapInput::ControlPointVelocity:
                        if ((usize)inputCP0 < info.controlpoints.size())
                            raw = reduceComponent(info.controlpoints[inputCP0].velocity, in_comp);
                        break;
                    case RemapInput::DistanceToControlPoint:
                        if ((usize)inputCP0 < info.controlpoints.size())
                            raw = (p.position.cast<double>() -
                                   info.controlpoints[inputCP0].resolved)
                                      .norm();
                        break;
                    case RemapInput::DeltaToControlPoint:
                        // (p.position - cp.resolved) reduced through the
                        // inputcomponent enum.  Authors driving (e.g.) only
                        // the x-axis displacement use inputcomponent: x.
                        if ((usize)inputCP0 < info.controlpoints.size()) {
                            Vector3d delta =
                                p.position.cast<double>() - info.controlpoints[inputCP0].resolved;
                            raw = reduceComponent(delta, in_comp);
                        }
                        break;
                    case RemapInput::DirectionToControlPoint:
                        // Normalised vector from particle toward the CP, then
                        // reduced via inputcomponent.  Useful for "drive
                        // velocity along the line to a CP" effects.
                        if ((usize)inputCP0 < info.controlpoints.size()) {
                            Vector3d toward =
                                info.controlpoints[inputCP0].resolved - p.position.cast<double>();
                            const double n = toward.norm();
                            if (n > 1e-9)
                                toward /= n;
                            else
                                toward.setZero();
                            raw = reduceComponent(toward, in_comp);
                        }
                        break;
                    case RemapInput::PositionBetweenTwoControlPoints:
                        // Scalar in [0, 1] giving the particle's projection
                        // along the line segment from CP0 → CP1.  Driver
                        // case: a rope whose colour gradients along its
                        // length without remapping per-particle index.
                        if ((usize)inputCP0 < info.controlpoints.size()) {
                            // Use inputcontrolpoint0 as CP0; inputcontrolpoint1
                            // is read for the opposite end.  Default 1 below.
                            int cp1_idx = 1;
                            // We cannot re-read JSON here; fall back to
                            // assuming inputcontrolpoint0+1 is the second CP
                            // when inputcontrolpoint1 was not authored.  The
                            // `outputCP0` we already capture is the wrong
                            // field; for correctness, route through CP0+1.
                            cp1_idx = std::min((int)info.controlpoints.size() - 1,
                                               inputCP0 + 1);
                            const Vector3d cp0 = info.controlpoints[inputCP0].resolved;
                            const Vector3d cp1 = info.controlpoints[cp1_idx].resolved;
                            const Vector3d line = cp1 - cp0;
                            const double   len2 = line.squaredNorm();
                            if (len2 > 1e-9) {
                                raw = std::clamp(
                                    (p.position.cast<double>() - cp0).dot(line) / len2,
                                    0.0,
                                    1.0);
                            }
                        }
                        break;
                    case RemapInput::LayerOrigin: {
                        // The owning layer's origin is not plumbed into
                        // ParticleInfo.  Until a driver wallpaper appears we
                        // log loudly the first time and read 0 — mirrors the
                        // collisionmodel approach.
                        static bool warned = false;
                        if (! warned) {
                            LOG_INFO("remapvalue input=layerorigin: not yet plumbed; reading 0");
                            warned = true;
                        }
                        raw = 0.0;
                        break;
                    }
                    case RemapInput::Random: raw = p.RandomFloat(); break;
                    case RemapInput::Noise: {
                        // Per-particle smooth-noise input source.  Samples 3D
                        // Perlin noise at the particle's position offset by
                        // scene time so the value drifts smoothly across the
                        // scene over time.  Honours `transformoctaves` for
                        // fbm-style summing — extra octaves stack higher-
                        // frequency detail on top of the base layer.  Useful
                        // for "wind drift" / "shimmer" effects that authors
                        // would otherwise route through a controlpoint
                        // animation.
                        const Vector3d ppos = p.position.cast<double>() * 0.01;
                        double sum = 0.0, amp = 1.0, freq = 1.0, maxAmp = 0.0;
                        for (int oct = 0; oct < transformoctaves; oct++) {
                            sum += amp * algorism::PerlinNoise(
                                             ppos.x() * freq + info.time,
                                             ppos.y() * freq,
                                             ppos.z() * freq);
                            maxAmp += amp;
                            amp *= 0.5;
                            freq *= 2.0;
                        }
                        if (maxAmp < 1e-9) maxAmp = 1.0;
                        raw = std::clamp((sum / maxAmp + 1.0) * 0.5, 0.0, 1.0);
                        break;
                    }
                    case RemapInput::Unknown: break; // raw stays 0 (matches no-branch-taken)
                    }

                    // 2) Normalise to [0, 1] over the author's input range.
                    double t = (raw - inMin) * in_inv;
                    if (t < 0.0) t = 0.0;
                    if (t > 1.0) t = 1.0;

                    // 3) Apply transform.  `transforminputscale` multiplies
                    //    BEFORE the transform so authors can speed up the sine
                    //    period (scale=2 = double-frequency oscillation).
                    //
                    //    The 7 transforms in the source enum:
                    //      none / linear:  identity pass-through
                    //      sine:           shifted into [0, 1]
                    //      square:         square wave (0 / 1 alternating)
                    //      saw:            sawtooth (fract(x))
                    //      triangle:       triangle wave (peak at 0.5)
                    //      simplexnoise:   smooth pseudo-random noise (1 octave)
                    //      fbmnoise:       fractal Brownian motion (`octaves`)
                    //
                    //    Legacy names `cosine`, `step`, `smoothstep` are kept as
                    //    aliases for back-compat with our prior shipping.
                    double xs = t * transforminputscale;
                    // `transforminputscale` pre-scales BEFORE the transform (so
                    // scale=2 doubles a sine period); the kernel takes the
                    // already-scaled xs.  `transformoctaves` (clamped [1,8]
                    // above) drives the fbmnoise octave loop.  Legacy names
                    // `cosine`, `step`, `smoothstep` are kept as aliases for
                    // back-compat with our prior shipping; `none`/`linear`/
                    // unknown pass through as identity.
                    double tx = applyRemapTransform(tx_kind, xs, transformoctaves);

                    // 4) Map into the author's output range.
                    double mapped = outMin + tx * (outMax - outMin);

                    // 5) Apply lifetime blend (degrades the operator's effect
                    //    toward the identity element of its operation).
                    double blend = bw.Factor(p);

                    auto apply_scalar = [&](double current, double op_val) -> double {
                        // `remap` is the universal default in the source
                        // operation enum: dest = remapped value (replace).
                        // Existing wallpapers that omit `operation` were parsed
                        // with `multiply` as the default in our older impl, so
                        // keep `multiply` as the no-string fallback to avoid
                        // shifting visuals on already-shipped scenes; authors
                        // who want the source-engine default behaviour write
                        // `operation: "remap"` (or the equivalent `"set"`).
                        return applyRemapOperation(op_kind, current, op_val, blend);
                    };

                    // 6) Write to output.  vec3 outputs broadcast the scalar
                    //    across xyz unless `outputcomponent` selects a single
                    //    axis (X/Y/Z); anything else (magnitude/all/...) falls
                    //    to the broadcast default, matching the current `else`.
                    switch (out_kind) {
                    case RemapOutput::Alpha: p.alpha = (float)apply_scalar(p.alpha, mapped); break;
                    case RemapOutput::Size: p.size = (float)apply_scalar(p.size, mapped); break;
                    case RemapOutput::Velocity: {
                        Vector3d v = p.velocity.cast<double>();
                        switch (out_comp) {
                        case RemapComponent::X: v.x() = apply_scalar(v.x(), mapped); break;
                        case RemapComponent::Y: v.y() = apply_scalar(v.y(), mapped); break;
                        case RemapComponent::Z: v.z() = apply_scalar(v.z(), mapped); break;
                        default:
                            v.x() = apply_scalar(v.x(), mapped);
                            v.y() = apply_scalar(v.y(), mapped);
                            v.z() = apply_scalar(v.z(), mapped);
                            break;
                        }
                        p.velocity = v.cast<float>();
                        break;
                    }
                    case RemapOutput::AngularVelocity: {
                        Vector3d v = p.angularVelocity.cast<double>();
                        v.x() = apply_scalar(v.x(), mapped);
                        v.y() = apply_scalar(v.y(), mapped);
                        v.z() = apply_scalar(v.z(), mapped);
                        p.angularVelocity = v.cast<float>();
                        break;
                    }
                    case RemapOutput::Rotation: {
                        Vector3d r = p.rotation.cast<double>();
                        r.x() = apply_scalar(r.x(), mapped);
                        r.y() = apply_scalar(r.y(), mapped);
                        r.z() = apply_scalar(r.z(), mapped);
                        p.rotation = r.cast<float>();
                        break;
                    }
                    case RemapOutput::Color: {
                        Vector3d c = p.color.cast<double>();
                        switch (out_comp) {
                        case RemapComponent::X: c.x() = apply_scalar(c.x(), mapped); break;
                        case RemapComponent::Y: c.y() = apply_scalar(c.y(), mapped); break;
                        case RemapComponent::Z: c.z() = apply_scalar(c.z(), mapped); break;
                        default:
                            c.x() = apply_scalar(c.x(), mapped);
                            c.y() = apply_scalar(c.y(), mapped);
                            c.z() = apply_scalar(c.z(), mapped);
                            break;
                        }
                        p.color = c.cast<float>();
                        break;
                    }
                    case RemapOutput::ControlPoint:
                        // Write back into a controlpoint's resolved position
                        // so subsequent operators in this tick (and the next
                        // tick's chain consumers via the resolver re-walk)
                        // see the driven value.  The next frame's resolve
                        // pass recomputes from the static authored offset, so
                        // writes are per-frame transient — exactly matching
                        // an author who scripts "drive CP1 from particle
                        // alpha each tick".
                        if ((usize)outputCP0 < info.controlpoints.size()) {
                            Vector3d cp = info.controlpoints[outputCP0].resolved;
                            switch (out_comp) {
                            case RemapComponent::X: cp.x() = apply_scalar(cp.x(), mapped); break;
                            case RemapComponent::Y: cp.y() = apply_scalar(cp.y(), mapped); break;
                            case RemapComponent::Z: cp.z() = apply_scalar(cp.z(), mapped); break;
                            default:
                                cp.x() = apply_scalar(cp.x(), mapped);
                                cp.y() = apply_scalar(cp.y(), mapped);
                                cp.z() = apply_scalar(cp.z(), mapped);
                                break;
                            }
                            info.controlpoints[outputCP0].resolved = cp;
                        }
                        break;
                    case RemapOutput::Unhandled:
                        // Unreachable: reported and short-circuited at parse time.
                        break;
                    }
                }
            };
        } else if (name == "capvelocity") {
            // Trivial velocity-magnitude clamp.  WE pre-computes 1/maxspeed
            // for SIMD micro-opt; we use one division per particle which is
            // negligible in practice.  Skip dead particles and zero-speed
            // particles to avoid divide-by-zero.
            float maxspeed = 100.0f;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "maxspeed", maxspeed);
            BlendWindow bw = BlendWindow::FromJson(wpj);
            return [maxspeed, bw](const ParticleInfo& info) {
                for (auto& p : info.particles) {
                    if (! PM::LifetimeOk(p)) continue;
                    double speed = p.velocity.cast<double>().norm();
                    if (speed <= maxspeed || speed < 1e-9) continue;
                    double factor = maxspeed / speed;
                    if (bw.Has()) {
                        // Lerp toward the identity (factor=1) by 1-blend so
                        // the cap softens out at the edges of the lifetime
                        // window.
                        double blend = bw.Factor(p);
                        factor = 1.0 + (factor - 1.0) * blend;
                    }
                    PM::MutiplyVelocity(p, factor);
                }
            };
        } else if (name == "maintaindistancetocontrolpoint") {
            // Singular form: clamp particles to a sphere of radius `distance`
            // around one controlpoint.  variablestrength=0 hard-snaps the
            // particle onto the sphere surface; >0 applies a soft spring
            // pull that scales with the distance error.  Authors use this
            // for orbit-style rings around a CP that follows audio amp.
            int   controlpoint = 0;
            float distance = 100.0f;
            float variablestrength = 0.0f;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "controlpoint", controlpoint);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "distance", distance);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "variablestrength", variablestrength);
            controlpoint = ClampCpIndex(controlpoint);
            BlendWindow bw = BlendWindow::FromJson(wpj);
            return [=](const ParticleInfo& info) {
                if ((usize)controlpoint >= info.controlpoints.size()) return;
                Vector3d cp = info.controlpoints[controlpoint].resolved;
                for (auto& p : info.particles) {
                    if (! PM::LifetimeOk(p)) continue;
                    Vector3d ppos = p.position.cast<double>();
                    Vector3d d    = ppos - cp;
                    double   dist = d.norm();
                    if (dist < 1e-6) continue;
                    double blend = bw.Factor(p);
                    if (variablestrength <= 0.0f) {
                        Vector3d target = cp + (d / dist) * distance;
                        Vector3d delta  = target - ppos;
                        PM::Move(p, Vector3d { delta * blend });
                    } else {
                        double pull = (distance - dist) * variablestrength * blend;
                        PM::Accelerate(p, (d / dist) * pull, info.time_pass);
                    }
                }
            };
        } else if (name == "collisionplane") {
            // Implicit-plane collision anchored at a CP.  The plane equation
            // a*x + b*y + c*z + d = 0 is shifted to the CP's frame and the
            // optional `distance` field offsets it along the plane normal.
            // Particles below the plane are snapped onto the surface and
            // their velocity reflected.
            std::array<float, 4> plane { 0.0f, 1.0f, 0.0f, 0.0f };
            int   controlpoint = 0;
            float distance     = 0.0f;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "plane", plane);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "controlpoint", controlpoint);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "distance", distance);
            controlpoint = ClampCpIndex(controlpoint);
            Vector3d normal_raw(plane[0], plane[1], plane[2]);
            if (normal_raw.norm() < 1e-9) normal_raw = Vector3d(0, 1, 0);
            const Vector3d normal   = normal_raw.normalized();
            const double   d_signed = plane[3];
            return [=](const ParticleInfo& info) {
                if ((usize)controlpoint >= info.controlpoints.size()) return;
                const Vector3d cp      = info.controlpoints[controlpoint].resolved;
                const double   plane_d = d_signed - normal.dot(cp) - distance;
                for (auto& p : info.particles) {
                    if (! PM::LifetimeOk(p)) continue;
                    const Vector3d ppos = p.position.cast<double>();
                    const double   sd   = normal.dot(ppos) + plane_d;
                    if (sd >= 0.0) continue;
                    p.position = (ppos - sd * normal).cast<float>();
                    ParticleCollision::ReflectVelocity(p, normal);
                }
            };
        } else if (name == "collisionsphere") {
            // Sphere collision centred at CP+origin.  Particles inside the
            // radius are pushed back to the surface and reflected.  This is
            // the from-outside (convex) variant; from-inside concave shells
            // would invert the test, gated on a flag we haven't observed yet.
            std::array<float, 3> origin { 0.0f, 0.0f, 0.0f };
            int   controlpoint = 0;
            float radius       = 100.0f;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "origin", origin);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "controlpoint", controlpoint);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "radius", radius);
            controlpoint = ClampCpIndex(controlpoint);
            const Vector3d local_origin(origin[0], origin[1], origin[2]);
            return [=](const ParticleInfo& info) {
                if ((usize)controlpoint >= info.controlpoints.size()) return;
                const Vector3d center = info.controlpoints[controlpoint].resolved + local_origin;
                for (auto& p : info.particles) {
                    if (! PM::LifetimeOk(p)) continue;
                    Vector3d d    = p.position.cast<double>() - center;
                    double   dist = d.norm();
                    if (dist >= radius || dist < 1e-9) continue;
                    Vector3d n = d / dist;
                    p.position = (center + n * radius).cast<float>();
                    ParticleCollision::ReflectVelocity(p, n);
                }
            };
        } else if (name == "collisionmodel") {
            // Stubbed: full impl needs BVH + ray-triangle against a referenced
            // model.  No driver wallpaper has been reported, so the operator
            // logs once at parse time and the per-frame lambda is a no-op —
            // particles pass through the model.  When a wallpaper actually
            // requires this, wire the model reference into ParticleInfo and
            // run the BVH walk here.
            LOG_INFO("collisionmodel not yet implemented — particles pass through model");
            return [](const ParticleInfo&) {};
        } else if (name == "collisionquad") {
            // Finite-quad collision.  The quad lives in a plane defined by
            // `plane` (the surface normal) and `forward` (a tangent vector
            // that defines the local +U axis once it has been orthogonalised
            // against the normal).  `size` gives the quad's full width and
            // height in those tangent directions; `origin` shifts the centre
            // off the controlpoint anchor.
            //
            // A particle crossing the plane is reflected only when the
            // crossing point falls inside the |U|, |V| half-extents — outside
            // those bounds the quad is invisible to that particle.  The
            // crossing test compares the current signed distance to the
            // signed distance one frame earlier (recovered from the velocity
            // step), so particles tunnelling through at high speed in a
            // single frame still trigger the bounce.
            std::array<float, 3> origin { 0.0f, 0.0f, 0.0f };
            std::array<float, 3> plane_v { 0.0f, 1.0f, 0.0f };
            std::array<float, 3> forward_v { 1.0f, 0.0f, 0.0f };
            std::array<float, 2> size { 100.0f, 100.0f };
            int                  controlpoint = 0;
            float                restitution  = 1.0f;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "origin", origin);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "plane", plane_v);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "forward", forward_v);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "size", size);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "controlpoint", controlpoint);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "restitution", restitution);
            controlpoint = ClampCpIndex(controlpoint);
            Vector3d n_raw(plane_v[0], plane_v[1], plane_v[2]);
            if (n_raw.norm() < 1e-9) n_raw = Vector3d(0, 1, 0);
            const Vector3d n = n_raw.normalized();
            Vector3d       fwd_raw(forward_v[0], forward_v[1], forward_v[2]);
            Vector3d       fwd_orth = fwd_raw - fwd_raw.dot(n) * n;
            if (fwd_orth.norm() < 1e-9) {
                // Forward parallel to normal → pick an arbitrary perpendicular axis.
                fwd_orth = (std::abs(n.x()) < 0.9) ? Vector3d(1, 0, 0).cross(n)
                                                   : Vector3d(0, 1, 0).cross(n);
            }
            const Vector3d forward_orth = fwd_orth.normalized();
            const Vector3d right        = forward_orth.cross(n).normalized();
            const Vector3d local_origin(origin[0], origin[1], origin[2]);
            const double   half_u = size[0] * 0.5;
            const double   half_v = size[1] * 0.5;
            return [=](const ParticleInfo& info) {
                if ((usize)controlpoint >= info.controlpoints.size()) return;
                const Vector3d center = info.controlpoints[controlpoint].resolved + local_origin;
                for (auto& p : info.particles) {
                    if (! PM::LifetimeOk(p)) continue;
                    const Vector3d ppos = p.position.cast<double>();
                    const Vector3d d    = ppos - center;
                    const double   sd   = d.dot(n);
                    // Recover previous-frame signed distance via the velocity step.
                    // Used to detect crossings within one tick rather than relying on
                    // the particle ending the frame on a specific side.
                    const Vector3d pvel = p.velocity.cast<double>();
                    const double   prev_sd = sd - pvel.dot(n) * info.time_pass;
                    const bool crossed = (sd >= 0.0) != (prev_sd >= 0.0);
                    if (! crossed) continue;
                    // Project particle onto the plane and decompose into local UV.
                    const Vector3d proj  = ppos - sd * n;
                    const Vector3d local = proj - center;
                    const double   u     = local.dot(forward_orth);
                    const double   v     = local.dot(right);
                    if (std::abs(u) > half_u || std::abs(v) > half_v) continue;
                    // Inside the quad bounds — snap to the plane and reflect.
                    p.position = (ppos - sd * n).cast<float>();
                    ParticleCollision::ReflectVelocity(p, n, restitution);
                }
            };
        } else if (name == "collisionbox" || name == "collisionbounds") {
            // Axis-aligned bounding-box collision anchored at a CP.  Particles
            // that cross any face of the box are clamped to the surface and
            // their velocity reflected along that axis only (per-axis bounce
            // — opposite-axis components keep their direction).
            //
            // The two operator names share an implementation: in the source
            // dispatcher both have the smallest collision-slot footprint and
            // only the CP slot is universally required.  `collisionbounds`
            // is the generic-bounds variant that — pending a scene-bounds
            // plumbing pass — falls through to the same per-axis test.
            //
            // Authors can override the box extents via `halfsize` (vec3,
            // `[hx, hy, hz]`).  Falls back to a large default (1024, 1024,
            // 256) so wallpapers that author no extent get a permissive box
            // and the operator effectively no-ops within typical scene
            // bounds — this matches the editor's "viewport boundaries"
            // semantic without having to plumb camera ortho extents into
            // ParticleInfo just yet.  When a driver wallpaper surfaces that
            // depends on viewport-tracking bounds, plumb scene ortho extents
            // through and prefer them when `halfsize` is unset.
            std::array<float, 3> halfsize { 1024.0f, 1024.0f, 256.0f };
            int   controlpoint = 0;
            float restitution  = 1.0f;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "halfsize", halfsize);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "controlpoint", controlpoint);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "restitution", restitution);
            controlpoint = ClampCpIndex(controlpoint);
            return [=](const ParticleInfo& info) {
                if ((usize)controlpoint >= info.controlpoints.size()) return;
                const Vector3d cp = info.controlpoints[controlpoint].resolved;
                for (auto& p : info.particles) {
                    if (! PM::LifetimeOk(p)) continue;
                    const Vector3d ppos = p.position.cast<double>();
                    Vector3d       local = ppos - cp;
                    bool           hit   = false;
                    for (int a = 0; a < 3; a++) {
                        const double h = (double)halfsize[a];
                        if (local[a] > h) {
                            local[a] = h;
                            if (p.velocity[a] > 0) {
                                p.velocity[a] = (float)(-(double)p.velocity[a] * restitution);
                            }
                            hit = true;
                        } else if (local[a] < -h) {
                            local[a] = -h;
                            if (p.velocity[a] < 0) {
                                p.velocity[a] = (float)(-(double)p.velocity[a] * restitution);
                            }
                            hit = true;
                        }
                    }
                    if (hit) p.position = (cp + local).cast<float>();
                }
            };
        } else if (name == "boids") {
            // Reynolds 1987 flocking — each particle steers based on its
            // neighbours within `neighborthreshold`: separation pushes
            // away from any q closer than `separationthreshold`, alignment
            // matches average neighbour velocity, cohesion pulls toward
            // the neighbourhood centroid.  Sum is added to velocity; final
            // speed is capped to maxspeed.  O(n²) but WE caps subsystems
            // at a few hundred particles so the cost is manageable.
            float neighborthreshold   = 1.0f;
            float separationthreshold = 1.0f;
            float separationfactor    = 1.0f;
            float cohesionfactor      = 1.0f;
            float alignmentfactor     = 1.0f;
            float maxspeed            = 100.0f;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "neighborthreshold", neighborthreshold);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "separationthreshold", separationthreshold);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "separationfactor", separationfactor);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "cohesionfactor", cohesionfactor);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "alignmentfactor", alignmentfactor);
            GET_JSON_NAME_VALUE_NOWARN(wpj, "maxspeed", maxspeed);
            BlendWindow bw = BlendWindow::FromJson(wpj);
            return [=](const ParticleInfo& info) {
                const usize  N  = info.particles.size();
                const double n2 = (double)neighborthreshold * neighborthreshold;
                const double s2 = (double)separationthreshold * separationthreshold;

                // SS8.1 — hoist per-particle Vector3d casts to a thread_local
                // SoA scratch built ONCE before the i-loop.  The inner j-loop
                // reads from scratch instead of re-casting Vector3f -> Vec3d
                // up to 3 times per (i, j) pair (sumSep/sumAli/sumCoh).  Cast
                // count: 3N^2 -> 2N.  Particle ticks are render-thread only,
                // so thread_local is safe (same property as the median
                // scratch in WPParticleRawGener.cpp).
                static thread_local std::vector<Vector3d> s_pos_d;
                static thread_local std::vector<Vector3d> s_vel_d;
                s_pos_d.resize(N);
                s_vel_d.resize(N);
                for (usize k = 0; k < N; ++k) {
                    s_pos_d[k] = info.particles[k].position.cast<double>();
                    s_vel_d[k] = info.particles[k].velocity.cast<double>();
                }

                for (usize i = 0; i < N; i++) {
                    auto& p = info.particles[i];
                    if (! PM::LifetimeOk(p)) continue;
                    Vector3d sumSep(0, 0, 0), sumAli(0, 0, 0), sumCoh(0, 0, 0);
                    int      nN = 0, nS = 0;
                    const Vector3d& ppos = s_pos_d[i];
                    const Vector3d& pvel = s_vel_d[i];
                    for (usize j = 0; j < N; j++) {
                        if (i == j) continue;
                        auto& q = info.particles[j];
                        if (! PM::LifetimeOk(q)) continue;
                        Vector3d d  = s_pos_d[j] - ppos;
                        double   sd = d.squaredNorm();
                        if (sd >= n2) continue;
                        nN++;
                        sumAli += s_vel_d[j];
                        sumCoh += s_pos_d[j];
                        if (sd < s2 && sd > 1e-12) {
                            double dist = std::sqrt(sd);
                            sumSep -= (d / dist) * (separationthreshold - dist);
                            nS++;
                        }
                    }
                    Vector3d sepF(0, 0, 0), aliF(0, 0, 0), cohF(0, 0, 0);
                    if (nS > 0) sepF = (sumSep / (double)nS) * separationfactor;
                    if (nN > 0) {
                        aliF = (sumAli / (double)nN - pvel) * alignmentfactor;
                        cohF = (sumCoh / (double)nN - ppos) * cohesionfactor;
                    }
                    double blend = bw.Factor(p);
                    PM::Accelerate(p, (sepF + aliF + cohF) * blend, info.time_pass);
                    double speed = p.velocity.cast<double>().norm();
                    if (speed > maxspeed && speed > 1e-9) {
                        PM::MutiplyVelocity(p, maxspeed / speed);
                    }
                }
            };
        } else if (name == "inheritvaluefromevent") {
            // Per-frame variant of `inheritinitialvaluefromevent`: every tick,
            // re-reads the parent-event particle's named property and writes it
            // into the child's CURRENT state (not init).  Lets a tethered child
            // track parent appearance over time — e.g. a glow trail behind a
            // colour-shifting comet keeps recolouring as the comet's per-frame
            // colour script runs.
            //
            // When a blend window is authored, the operator interpolates from
            // the child's existing value to the parent's value by `factor`:
            // factor=1 fully copies (matches the no-blend default), factor=0
            // leaves the child untouched.  This matches the universal blend-
            // window semantic (fade the operator's effect in/out across
            // lifetime) — at factor=0 the operator is a no-op so the child
            // free-runs; at factor=1 the operator dominates so the child
            // tracks the parent.
            //
            // No-op when info.instance is null (STATIC top-level), when there
            // is no live parent particle (parent dead, missing link), or when
            // the input string is unrecognised.
            std::string input;
            GET_JSON_NAME_VALUE_NOWARN(wpj, "input", input);
            BlendWindow bw = BlendWindow::FromJson(wpj);
            return [input, bw](const ParticleInfo& info) {
                if (info.instance == nullptr) return;
                const Particle* parent = info.instance->GetEventParentParticle();
                if (parent == nullptr) return;
                for (auto& p : info.particles) {
                    if (! PM::LifetimeOk(p)) continue;
                    double f = bw.Factor(p);
                    if (f <= 0.0) continue;
                    if (input == "color" || input == "particlecolor") {
                        p.color = (p.color.cast<double>() * (1.0 - f) +
                                   parent->color.cast<double>() * f)
                                      .cast<float>();
                    } else if (input == "size" || input == "particlesize") {
                        p.size = (float)(p.size * (1.0 - f) + parent->size * f);
                    } else if (input == "alpha" || input == "opacity" ||
                               input == "particlealpha") {
                        p.alpha = (float)(p.alpha * (1.0 - f) + parent->alpha * f);
                    } else if (input == "velocity" || input == "particlevelocity") {
                        p.velocity = (p.velocity.cast<double>() * (1.0 - f) +
                                      parent->velocity.cast<double>() * f)
                                         .cast<float>();
                    } else if (input == "rotation" || input == "particlerotation") {
                        p.rotation = (p.rotation.cast<double>() * (1.0 - f) +
                                      parent->rotation.cast<double>() * f)
                                         .cast<float>();
                    }
                }
            };
        } else if (name == "controlpointattract" || name == "controlpointforce") {
            // controlpointattract pulls particles toward a controlpoint.
            // controlpointforce is a project-local sibling that pushes
            // particles AWAY from the controlpoint instead.  Mathematically
            // it's equivalent to `controlpointattract` with a negated scale
            // — no shipped scene authors `controlpointforce` (the source
            // operator surface only documents `controlpointattract`), so
            // this branch keeps the alias working for project-local scenes
            // that may have used it while normalising both into a single
            // implementation.  Authors writing new scenes should prefer
            // `controlpointattract` with a negative `scale` to repel.
            ControlPointForce c = ControlPointForce::ReadFromJson(wpj);
            BlendWindow bw      = BlendWindow::FromJson(wpj);
            const bool repel    = (name == "controlpointforce");
            return [=](const ParticleInfo& info) {
                Vector3d offset = info.controlpoints[c.controlpoint].resolved +
                                  Vector3f { c.origin.data() }.cast<double>();
                for (auto& p : info.particles) {
                    Vector3d toward   = offset - PM::GetPos(p).cast<double>();
                    double   distance = toward.norm();
                    if (distance >= c.threshold) continue;
                    if (distance < 1e-9) continue;
                    Vector3d direction = repel ? -toward.normalized()
                                               :  toward.normalized();
                    PM::Accelerate(p, direction * c.scale * bw.Factor(p), info.time_pass);
                }
            };
        }
    } while (false);
    return [](const ParticleInfo&) {
    };
}

namespace
{
// Box and sphere emitter args share every field except shape (minDistance/
// maxDistance differ in rank -- array vs. scalar) and sphere's extra `sign`.
// Pulled out so genParticleEmittOp's two branches don't duplicate the other
// ten assignments.
template<class Args>
void setSharedEmitterFields(Args& args, const wpscene::Emitter& wpe, bool sort, u32 batch_size,
                            float burst_rate) {
    args.emitSpeed     = wpe.rate;
    args.directions    = wpe.directions;
    args.orgin         = wpe.origin;
    args.one_per_frame = wpe.flags[wpscene::Emitter::FlagEnum::one_per_frame];
    args.instantaneous = wpe.instantaneous;
    args.minSpeed      = wpe.speedmin;
    args.maxSpeed      = wpe.speedmax;
    args.sort          = sort;
    args.batchSize     = batch_size;
    args.burstRate     = burst_rate;
}
} // namespace

ParticleEmittOp WPParticleParser::genParticleEmittOp(const wpscene::Emitter& wpe, bool sort,
                                                     u32 batch_size, float burst_rate) {
    ParticleEmittOp baseOp;
    if (wpe.name == "boxrandom") {
        ParticleBoxEmitterArgs box;
        setSharedEmitterFields(box, wpe, sort, batch_size, burst_rate);
        box.minDistance = wpe.distancemin;
        box.maxDistance = wpe.distancemax;
        baseOp          = ParticleBoxEmitterArgs::MakeEmittOp(box);
    } else if (wpe.name == "sphererandom") {
        ParticleSphereEmitterArgs sphere;
        setSharedEmitterFields(sphere, wpe, sort, batch_size, burst_rate);
        sphere.minDistance = wpe.distancemin[0];
        sphere.maxDistance = wpe.distancemax[0];
        sphere.sign        = wpe.sign;
        baseOp             = ParticleSphereEmitterArgs::MakeEmittOp(sphere);
    } else {
        return [](std::vector<Particle>&, std::vector<ParticleInitOp>&, uint32_t, float) {
        };
    }

    // Wrap with periodic emission if configured
    bool hasPeriodic = wpe.maxperiodicduration > 0 || wpe.maxperiodicdelay > 0;
    if (hasPeriodic) {
        // A phase must have positive length: a range reaching below zero (negative minimum, or
        // NaN) can draw zero or less, and the phase loop below would then never catch up. A
        // tiny positive length is floored for the same reason: 1 ns phases are ten million loop
        // steps per tick, and nothing shorter than a millisecond is visible at any frame rate.
        static constexpr double kMinPhaseSec = 1e-3;
        auto                    drawPhase    = [](float mn, float mx) -> double {
            if (! (mx > 0)) return 0.1;
            const double d = Random::get((double)mn, (double)mx);
            return d > 0 ? std::max(d, kMinPhaseSec) : 0.1;
        };
        // Even floored phases add up over a long stall's time step; past this many steps in one
        // tick the remaining time is folded into the current phase instead of walked.
        static constexpr int kMaxPhaseStepsPerTick = 10000;
        float minDelay = wpe.minperiodicdelay;
        float maxDelay = wpe.maxperiodicdelay;
        float minDur   = wpe.minperiodicduration;
        float maxDur   = wpe.maxperiodicduration;
        u32   maxPer   = wpe.maxtoemitperperiod;
        float rate     = wpe.rate;

        // phaseDur/timer's initial values are drawn lazily on first invocation (below),
        // not here: this wrapper is built on the scene-parse thread, while
        // WEK_DETERMINISTIC only seeds the render thread's Random engine that later
        // calls the returned closure.
        double phaseDur            = 0.1;
        double totalCycle          = (minDur + maxDur) * 0.5 + (minDelay + maxDelay) * 0.5;
        double timer               = 0.0;
        bool   active              = true;
        u32    emittedCount        = 0;
        bool   periodicPhaseInited = false;

        baseOp = [=, baseOp = std::move(baseOp)](std::vector<Particle>&       ps,
                                                 std::vector<ParticleInitOp>& inis,
                                                 u32                          maxcount,
                                                 double                       timepass) mutable {
            if (! periodicPhaseInited) {
                // Random initial phase offset so different instances don't fire simultaneously
                phaseDur            = drawPhase(minDur, maxDur);
                timer               = totalCycle > 0 ? Random::get(0.0, totalCycle) : 0.0;
                periodicPhaseInited = true;
            }
            bool justActivated = false;
            timer += timepass;
            int steps = 0;
            while (timer >= phaseDur) {
                if (++steps > kMaxPhaseStepsPerTick) {
                    timer = std::fmod(timer, phaseDur);
                    break;
                }
                timer -= phaseDur;
                active = ! active;
                if (active) {
                    phaseDur      = drawPhase(minDur, maxDur);
                    emittedCount  = 0;
                    justActivated = true;
                } else {
                    phaseDur = drawPhase(minDelay, maxDelay);
                }
            }
            if (active && (maxPer == 0 || emittedCount < maxPer)) {
                u32 aliveBefore = 0;
                if (maxPer > 0) {
                    for (const auto& p : ps)
                        if (ParticleModify::LifetimeOk(p)) aliveBefore++;
                }

                // For non-rope periodic emitters with maxtoemitperperiod, burst at start.
                // For ropes: let them grow naturally (1 per frame via baseOp).
                double effectiveTime = timepass;
                if (justActivated && maxPer > 0 && batch_size <= 1 && rate > 0.0f) {
                    // Time to emit exactly maxPer at the configured rate. baseOp doesn't
                    // know about maxPer, so a too-large effectiveTime would overshoot the
                    // pool (post-emit cap only blocks subsequent ticks, not the overshoot).
                    double burstTime = (double)maxPer / rate;
                    if (burstTime > effectiveTime) effectiveTime = burstTime;
                }

                baseOp(ps, inis, maxcount, effectiveTime);

                if (maxPer > 0) {
                    u32 aliveAfter = 0;
                    for (const auto& p : ps)
                        if (ParticleModify::LifetimeOk(p)) aliveAfter++;
                    if (aliveAfter > aliveBefore) emittedCount += (aliveAfter - aliveBefore);
                }
            }
        };
    }

    // Wrap with duration limiter if configured (outermost wrapper)
    float duration = wpe.duration;
    if (duration > 0.0f) {
        return
            [duration, elapsed = 0.0, baseOp = std::move(baseOp)](std::vector<Particle>&       ps,
                                                                  std::vector<ParticleInitOp>& inis,
                                                                  u32    maxcount,
                                                                  double timepass) mutable {
                elapsed += timepass;
                if (elapsed <= duration) {
                    baseOp(ps, inis, maxcount, timepass);
                }
            };
    }

    return baseOp;
}
