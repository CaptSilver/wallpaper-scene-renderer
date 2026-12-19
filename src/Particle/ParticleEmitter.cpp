#include "ParticleEmitter.h"
#include "ParticleModify.h"
#include "Utils/Algorism.h"
#include "Utils/Logging.h"
#include "Utils/Algorism.h"
#include "Core/Random.hpp"

#include <Eigen/src/Core/Matrix.h>
#include <random>
#include <array>
#include <cmath>
#include <limits>
#include <tuple>

using namespace wallpaper;

typedef std::function<Particle()> GenParticleOp;
typedef std::function<Particle()> SpwanOp;

namespace
{

inline std::tuple<u32, bool> FindLastParticle(std::span<const Particle> ps, u32 last) {
    for (u32 i = last; i < ps.size(); i++) {
        if (! ParticleModify::LifetimeOk(ps[i])) return { i, true };
    }
    return { 0, false };
}

inline u32 GetEmitNum(double& timer, float speed) {
    // Rate comes from workshop JSON ("rate"), and instanceoverride.count can flip its
    // sign on the way in, so it is untrusted; a property script can also feed it
    // Infinity or NaN.  A negative rate makes emitDur negative, so the `emitDur > timer`
    // early-out never fires and the drain below would run forever -- on the render
    // thread, which then deadlocks the GUI thread at Looper::stop()'s join.  An infinite
    // rate gives emitDur == 0 with the same result.  Reject anything that is not finite
    // and positive; the comparison also swallows NaN.  A rate of exactly 0 returns 0.
    if (! (speed > 0.0f) || ! std::isfinite(speed)) return 0;
    // A non-finite timer would stay non-finite for good (inf + x == inf, NaN + x == NaN),
    // killing the emitter, so drop it rather than carry it into the next tick.
    if (! std::isfinite(timer)) {
        timer = 0;
        return 0;
    }
    double emitDur = 1.0 / (double)speed;
    if (! (emitDur > 0.0)) return 0;
    if (emitDur > timer) return 0;
    // Drain with fmod rather than repeated subtraction: above ~2^53 emitDurs the
    // subtraction no longer changes the timer and never terminates, and below that it
    // costs one iteration per emitDur.
    double n = std::floor(timer / emitDur);
    timer    = std::fmod(timer, emitDur);
    if (timer < 0) timer = 0;
    // The caller bounds spawns by maxcount, so saturating here only keeps the cast defined.
    constexpr double kMaxNum = (double)std::numeric_limits<u32>::max();
    return n >= kMaxNum ? std::numeric_limits<u32>::max() : (u32)n;
}

inline void Emitt(std::vector<Particle>& particles, u32 num, u32 maxcount, bool sort,
                 SpwanOp Spwan) {
    u32  lastPartcle = 0;
    bool has_dead    = true;
    u32  i           = 0;

    for (i = 0; i < num; i++) {
        if (has_dead) {
            auto [r1, r2] = FindLastParticle(particles, lastPartcle);
            lastPartcle   = r1;
            has_dead      = r2;
        }
        if (has_dead) {
            particles[lastPartcle] = Spwan();

        } else {
            if (maxcount == particles.size()) break;
            particles.push_back(Spwan());
        }
    }

    if (sort && i > 0) {
        // old << new << dead.  Skipping when no particles were emitted is
        // safe: the parent ParticleSystem resets IsNew() before calling
        // Emitt, so num==0 means no new IsNew()==true particles entered the
        // population and the partition's only remaining work would be moving
        // newly-dead particles to the tail.  Consumers iterate-and-check
        // LifetimeOk per element, so that delayed move is a cache-locality
        // wash, not a correctness loss — and the no-emit case is the dominant
        // tick for sort:true subsystems that have reached steady state.
        std::stable_sort(particles.begin(), particles.end(), [](const auto& a, const auto& b) {
            bool l_a = ParticleModify::LifetimeOk(a);
            bool l_b = ParticleModify::LifetimeOk(b);

            return (l_a && ! l_b) ||
                   (l_a && l_b && ! ParticleModify::IsNew(a) && ParticleModify::IsNew(b));
        });
    }
}

inline Particle Spwan(GenParticleOp gen, std::vector<ParticleInitOp>& inis, double duration) {
    auto particle = gen();
    // Seed the per-particle stable random.  Operators (most notably remapvalue
    // with `input: random`) hash this seed into a deterministic [0, 1] float so
    // a single spawn picks one random alpha/size/etc. and keeps it across the
    // particle's whole life rather than flickering each frame.  Lower bound 1
    // keeps the seed non-zero so RandomFloat() never hits its unseeded fallback.
    particle.random_seed = Random::get<uint32_t>(1u, 0xffffffffu);
    for (auto& el : inis) el(particle, duration);
    return particle;
}

inline void ApplySign(Eigen::Vector3d& p, int32_t x, int32_t y, int32_t z) noexcept {
    if (x != 0) {
        p.x() = std::abs(p.x()) * (float)x;
    }
    if (y != 0) {
        p.y() = std::abs(p.y()) * (float)y;
    }
    if (z != 0) {
        p.z() = std::abs(p.z()) * (float)z;
    }
}
} // namespace

u32 EmitScheduler::Next(const EmitScheduleParams& p, double timepass) {
    u32 emit_num = 0;
    // A non-finite step would poison the accumulators for good: inf leaves burstTimer at inf
    // (inf - burstRate == inf, so the batch re-arms every tick) and NaN makes the re-arm
    // comparison false forever (the emitter dies after its first batch).  Drop the step.
    if (! std::isfinite(timepass)) timepass = 0;
    if (p.burstRate > 0) {
        if (! burstTimerInited) {
            // Random initial phase so multiple emitters don't fire in sync
            burstTimer       = Random::get(0.0, (double)p.burstRate);
            burstTimerInited = true;
        }
        // Burst mode: bolt grows at base rate, pauses between bursts
        burstTimer += timepass;
        // Two huge finite steps can still overflow the sum.
        if (! std::isfinite(burstTimer)) burstTimer = 0;
        if (burstTimer >= p.burstRate) {
            burstTimer -= p.burstRate;
            timer        = 0;
            batchEmitted = 0;
        }
        if (batchEmitted < p.batchSize) {
            timer += timepass;
            emit_num = GetEmitNum(timer, p.emitSpeed);
            // Cap to 1 per frame — bolt grows visibly, prevents zero-length segments
            if (emit_num > 1) emit_num = 1;
            // Cap to remaining batch
            u32 remaining = p.batchSize - batchEmitted;
            if (emit_num > remaining) emit_num = remaining;
            batchEmitted += emit_num;
        }
    } else {
        // Continuous mode
        timer += timepass;
        emit_num = GetEmitNum(timer, p.emitSpeed);
        // For rope: 1 per frame so bolt grows visibly
        if (p.batchSize > 1 || p.one_per_frame) {
            if (emit_num > 1) emit_num = 1;
        }
    }
    return emit_num;
}

ParticleEmittOp ParticleBoxEmitterArgs::MakeEmittOp(ParticleBoxEmitterArgs a) {
    EmitScheduleParams schedParams { a.emitSpeed, a.one_per_frame, a.batchSize, a.burstRate };
    EmitScheduler      sched(schedParams);
    return [a, schedParams, sched](std::vector<Particle>&       ps,
                                   std::vector<ParticleInitOp>& inis,
                                   u32                          maxcount,
                                   double                       timepass) mutable {
        auto GenBox = [&]() {
            Eigen::Vector3d pos;
            for (int32_t i = 0; i < 3; i++)
                pos[i] = algorism::lerp(Random::get(-1.0, 1.0), a.minDistance[i], a.maxDistance[i]);
            auto p = Particle();
            pos    = pos.cwiseProduct(Eigen::Vector3f { a.directions.data() }.cast<double>());
            ParticleModify::MoveTo(p, pos);
            ParticleModify::ChangeVelocity(
                p, Eigen::Vector3d { Random::get(a.minSpeed, a.maxSpeed) * pos.normalized() });

            ParticleModify::Move(p, a.orgin[0], a.orgin[1], a.orgin[2]);
            return p;
        };

        u32 emit_num = sched.Next(schedParams, timepass);
        emit_num     = a.instantaneous > 0 && ps.empty() ? a.instantaneous : emit_num;
        Emitt(ps, emit_num, maxcount, a.sort, [&]() {
            return Spwan(GenBox, inis, 1.0f / a.emitSpeed);
        });
    };
}

ParticleEmittOp ParticleSphereEmitterArgs::MakeEmittOp(ParticleSphereEmitterArgs a) {
    using namespace Eigen;
    EmitScheduleParams schedParams { a.emitSpeed, a.one_per_frame, a.batchSize, a.burstRate };
    EmitScheduler      sched(schedParams);
    return [a, schedParams, sched](std::vector<Particle>&       ps,
                                   std::vector<ParticleInitOp>& inis,
                                   u32                          maxcount,
                                   double                       timepass) mutable {
        auto GenSphere = [&]() {
            auto   p = Particle();
            double r = algorism::lerp(
                std::pow(Random::get(0.0, 1.0), 1.0 / 3.0), a.minDistance, a.maxDistance);
            Eigen::Vector3d sp = r * algorism::GenSphereSurfaceNormal(
                                         [](double u, double o) {
                                             return Random::get<std::normal_distribution<>>(u, o);
                                         },
                                         Eigen::Vector3f { a.directions.data() }.cast<double>());
            ApplySign(sp, a.sign[0], a.sign[1], a.sign[2]);

            ParticleModify::MoveTo(p, sp);
            ParticleModify::ChangeVelocity(
                p, Eigen::Vector3d { Random::get(a.minSpeed, a.maxSpeed) * sp.normalized() });

            ParticleModify::Move(
                p, Eigen::Vector3d { Eigen::Vector3f { a.orgin.data() }.cast<double>() });
            return p;
        };

        u32 emit_num = sched.Next(schedParams, timepass);
        emit_num     = a.instantaneous > 0 && ps.empty() ? a.instantaneous : emit_num;
        Emitt(ps, emit_num, maxcount, a.sort, [&]() {
            return Spwan(GenSphere, inis, 1.0f / a.emitSpeed);
        });
    };
}
