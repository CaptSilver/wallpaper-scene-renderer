#include "WPParticleRawGener.h"
#include "WPParticleRawGener_TestHooks.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <Eigen/Dense>
#include <array>

#include "Core/Literals.hpp"
#include "SpecTexs.hpp"
#include "ParticleModify.h"
#include "Particle/RopeMedian.hpp"
#include "ParticleSystem.h"

#include "Utils/Logging.h"

using namespace wallpaper;
using namespace Eigen;

struct WPGOption {
    bool thick_format { false };
    bool geometry_shader { false };
};

namespace
{
// Per-thread probe slot for the rope-gen scratch buffers.  Captured at the
// START of each rope-gen call (before clear/resize), so the test suite can
// observe the carry-over capacity from the previous call on this thread.
// On the local-scratch path the entry-capacity is always 0; under the
// thread_local promotion it retains the high-water mark across calls.
thread_local wallpaper::test_hooks::RopeScratchProbe g_lastRopeProbe {};

inline usize vertexCapacityCount(const SceneVertexArray& sv) noexcept {
    const usize one_size = sv.OneSize();
    return one_size > 0 ? sv.CapacitySize() / one_size : 0;
}

// Throttled error when a GS particle packer fills the vertex array's
// pre-allocated capacity; prevents silently publishing a RenderVertexCount
// past the GPU sub-buffer.
void logGSVertexCapacityOverflow(const char* packer, usize written, usize capacity_verts) noexcept {
    static std::atomic<u64> s_reports { 0 };
    if (s_reports.fetch_add(1, std::memory_order_relaxed) % 600 == 0) {
        LOG_ERROR("%s: vertex buffer full at %zu/%zu vertices; remaining particles dropped",
                  packer,
                  written,
                  capacity_verts);
    }
}

inline void AssignVertexTimes(std::span<float> dst, std::span<const float> src, uint num) noexcept {
    const uint dst_one_size = dst.size() / num;
    for (uint i = 0; i < num; i++) {
        std::copy(src.begin(), src.end(), dst.begin() + i * dst_one_size);
    }
}

inline void AssignVertex(std::span<float> dst, std::span<const float> src, uint num) noexcept {
    const uint dst_one_size = dst.size() / num;
    const uint src_one_size = src.size() / num;
    for (uint i = 0; i < num; i++) {
        std::copy_n(src.begin() + i * src_one_size, src_one_size, dst.begin() + i * dst_one_size);
    }
}

// Parent-alpha inheritance: walk up the bounded_data chain and multiply each ancestor
// particle's current alpha into a running factor.  This is WE's implicit semantic for
// nested particles — a child is only as visible as its parent chain.
//
// Critical for NieR 2B thunderbolt_glow and thunderbolt_beam_child: the main bolt
// particle has a full alpha pipeline (alphafade fadeouttime=0.5, alphachange 10→1,
// oscillatealpha, remapvalue sine on opacity) but the glow/beam_child subsystems
// compute their own alpha from their own operators — without inheritance they don't
// know the parent bolt is fading, and their short-lifetime sprites "pop off" at
// end-of-life instead of riding down with the parent.
//
// Multiplicative because visibility composes: P(child seen) = P(child) × P(parent).
// Invisible intermediate spawners (child_spawner has no alphafade, p.alpha≈1) are a
// no-op in the product, so the beam_child inherits the grandparent bolt's fade without
// special-casing.  Depth cap is a safety net against runaway chains.
inline float AncestorAlphaFactor(const ParticleInstance& inst) noexcept {
    float                         factor = 1.0f;
    const ParticleInstance*       cur    = &inst;
    constexpr int                 kMaxDepth = 8;
    for (int d = 0; d < kMaxDepth; d++) {
        const auto& bd = cur->GetBoundedData();
        if (bd.parent == nullptr || bd.particle_idx < 0) break;
        auto parent_particles = bd.parent->Particles();
        if ((std::size_t)bd.particle_idx >= parent_particles.size()) break;
        factor *= parent_particles[bd.particle_idx].alpha;
        cur = bd.parent;
    }
    return factor;
}

inline usize GenParticleData(std::span<const std::unique_ptr<ParticleInstance>> instances,
                             const ParticleRawGenSpecOp& specOp, WPGOption opt,
                             SceneVertexArray& sv) noexcept {
    std::array<float, 32 * 4> storage;

    float* data = storage.data();

    const auto one_size   = sv.OneSize();
    const auto totle_size = 4 * one_size;
    usize      i { 0 };
    for (const auto& inst : instances) {
        if (inst->IsNoLiveParticle()) continue;
        const float anc_alpha = AncestorAlphaFactor(*inst);

        for (const auto& p : inst->Particles()) {
            if (! ParticleModify::LifetimeOk(p)) {
                continue;
            }

            float lifetime = p.lifetime;
            specOp(p, { &lifetime });

            auto  pos  = inst->GetBoundedData().pos + p.position;
            float size = p.size / 2.0f;

            usize offset = 0;

            // pos
            AssignVertexTimes(
                { data + offset, totle_size }, std::array { pos[0], pos[1], pos[2] }, 4);
            offset += 4;
            // TexCoordVec4
            float      rz = p.rotation[2];
            std::array t { 0.0f, 1.0f, rz, size, 1.0f, 1.0f, rz, size,
                           1.0f, 0.0f, rz, size, 0.0f, 0.0f, rz, size };
            AssignVertex({ data + offset, totle_size }, t, 4);
            offset += 4;

            // color (alpha inherits multiplicatively from bounded ancestor chain)
            AssignVertexTimes({ data + offset, totle_size },
                              std::array { p.color[0], p.color[1], p.color[2], p.alpha * anc_alpha },
                              4);
            offset += 4;

            if (opt.thick_format) {
                AssignVertexTimes(
                    { data + offset, totle_size },
                    std::array { p.velocity[0], p.velocity[1], p.velocity[2], lifetime },
                    4);
                offset += 4;
            }
            // TexCoordC2
            AssignVertexTimes(
                { data + offset, totle_size }, std::array { p.rotation[0], p.rotation[1] }, 4);

            sv.SetVertexs((i++) * 4, { data, totle_size });
        }
    }
    return i;
}

// GS path: 1 vertex per particle (geometry shader expands to quad)
// When GS_ENABLED, the vertex shader reads all 3 rotation components from a_TexCoordVec4.xyz
// and particle size from a_TexCoordVec4.w. a_TexCoordC2 is not used.
inline usize GenParticleDataGS(std::span<const std::unique_ptr<ParticleInstance>> instances,
                               const ParticleRawGenSpecOp& specOp, WPGOption opt,
                               SceneVertexArray& sv) noexcept {
    std::array<float, 32> storage {};
    float*                data = storage.data();

    const auto one_size = sv.OneSize();
    usize      i { 0 };
    for (const auto& inst : instances) {
        if (inst->IsNoLiveParticle()) continue;
        const float anc_alpha = AncestorAlphaFactor(*inst);

        for (const auto& p : inst->Particles()) {
            if (! ParticleModify::LifetimeOk(p)) continue;

            float lifetime = p.lifetime;
            specOp(p, { &lifetime });

            auto  pos  = inst->GetBoundedData().pos + p.position;
            float size = p.size / 2.0f;

            usize offset = 0;

            // a_Position (vec3, padded to 4 floats in vertex layout)
            std::copy_n(std::array { pos[0], pos[1], pos[2], 0.0f }.data(), 4, data + offset);
            offset += 4;
            // a_TexCoordVec4: rotation.xyz + size (GS reads all 3 rotation components)
            std::copy_n(std::array { p.rotation[0], p.rotation[1], p.rotation[2], size }.data(),
                        4,
                        data + offset);
            offset += 4;
            // a_Color (alpha inherits multiplicatively from bounded ancestor chain)
            std::copy_n(
                std::array { p.color[0], p.color[1], p.color[2], p.alpha * anc_alpha }.data(),
                4,
                data + offset);
            offset += 4;

            if (opt.thick_format) {
                // a_TexCoordVec4C1: velocity + lifetime
                std::copy_n(
                    std::array { p.velocity[0], p.velocity[1], p.velocity[2], lifetime }.data(),
                    4,
                    data + offset);
                offset += 4;
            }

            if (! sv.SetVertexs(i, { data, one_size })) {
                logGSVertexCapacityOverflow("GenParticleDataGS", i, vertexCapacityCount(sv));
                return i;
            }
            i++;
        }
    }
    return i;
}

inline size_t GenRopeParticleData(std::span<const Particle> particles, const Vector3f& inst_pos,
                                  const ParticleRawGenSpecOp& specOp, WPGOption opt,
                                  SceneVertexArray& sv, size_t start_idx,
                                  float anc_alpha = 1.0f) {
    std::array<float, 32 * 4> storage;
    float*                    data = storage.data();

    const auto one_size   = sv.OneSize();
    const auto totle_size = one_size * 4;
    size_t     seg_count  = 0;

    // Collect alive particle indices to connect consecutive alive ones.
    // GenGLData runs only on the render thread, so a function-local
    // thread_local retains capacity across frames safely — same justification
    // as s_medianScratch in the GS rope path below.  After the first warm
    // frame, reserve() is a no-op and no allocation occurs.
    static thread_local std::vector<size_t> alive;
    alive.clear();
    alive.reserve(particles.size());
    for (size_t i = 0; i < particles.size(); i++) {
        if (ParticleModify::LifetimeOk(particles[i])) alive.push_back(i);
    }

    // Probe slot for the test_hooks suite (cheap: 6 word writes).  Records
    // actual capacity of the scratch vector USED in this call: under static
    // thread_local the capacity retains the high-water across same-thread
    // calls.  Non-GS path uses only `alive`; positions/seg_lens slots
    // zeroed for completeness.
    g_lastRopeProbe.alive_capacity     = alive.capacity();
    g_lastRopeProbe.alive_data         = alive.data();
    g_lastRopeProbe.positions_capacity = 0;
    g_lastRopeProbe.positions_data     = nullptr;
    g_lastRopeProbe.seg_lens_capacity  = 0;
    g_lastRopeProbe.seg_lens_data      = nullptr;

    float trail_length = (float)alive.size();

    for (size_t ai = 1; ai < alive.size(); ai++) {
        const auto& pre_p = particles[alive[ai - 1]];
        const auto& p     = particles[alive[ai]];

        float  size   = p.size / 2.0f;
        size_t offset = 0;

        float lifetime = p.lifetime;
        specOp(p, { &lifetime });
        float trail_position = (float)(ai - 1);

        // Add instance position offset
        Vector3f sp_pos  = Vector3f { pre_p.position } + inst_pos;
        Vector3f ep_pos  = Vector3f { p.position } + inst_pos;
        Vector3f pos_vec = ep_pos - sp_pos;

        Vector3f cp_vec = AngleAxisf(p.rotation[2] + (float)M_PI / 2.0f, Vector3f::UnitZ()) *
                          Vector3f { 0.0f, size / 2.0f, 0.0f };
        cp_vec = pos_vec.normalized().dot(cp_vec) > 0 ? cp_vec : -1.0f * cp_vec;

        Vector3f scp = sp_pos + cp_vec;
        Vector3f ecp = ep_pos - cp_vec;

        // a_PositionVec4: start pos + size
        AssignVertexTimes(
            { data + offset, totle_size }, std::array { sp_pos[0], sp_pos[1], sp_pos[2], size }, 4);
        offset += 4;
        // a_TexCoordVec4: end pos + trail_length
        AssignVertexTimes({ data + offset, totle_size },
                          std::array { ep_pos[0], ep_pos[1], ep_pos[2], trail_length },
                          4);
        offset += 4;
        // a_TexCoordVec4C1: cp start + trail_position
        AssignVertexTimes({ data + offset, totle_size },
                          std::array { scp[0], scp[1], scp[2], trail_position },
                          4);
        offset += 4;

        if (opt.thick_format) {
            // a_TexCoordVec4C2: cp end pos, size_end
            AssignVertexTimes(
                { data + offset, totle_size }, std::array { ecp[0], ecp[1], ecp[2], size }, 4);
            offset += 4;
            // a_TexCoordVec4C3: color_end (ancestor-alpha inherit)
            AssignVertexTimes({ data + offset, totle_size },
                              std::array { p.color[0], p.color[1], p.color[2], p.alpha * anc_alpha },
                              4);
            offset += 4;
            // a_TexCoordC4
            std::array t { 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
            AssignVertex({ data + offset, totle_size }, t, 4);
            offset += 4;
        } else {
            // a_TexCoordVec3C2: cp end pos
            AssignVertexTimes(
                { data + offset, totle_size }, std::array { ecp[0], ecp[1], ecp[2] }, 4);
            offset += 4;
            // a_TexCoordC3
            std::array t { 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
            AssignVertex({ data + offset, totle_size }, t, 4);
            offset += 4;
        }

        // a_Color (ancestor-alpha inherit)
        AssignVertexTimes({ data + offset, totle_size },
                          std::array { p.color[0], p.color[1], p.color[2], p.alpha * anc_alpha },
                          4);

        sv.SetVertexs((start_idx + seg_count) * 4, { data, totle_size });
        seg_count++;
    }
    return seg_count;
}

// GS rope: 1 vertex per segment (geometry shader expands to triangle strip)
inline size_t GenRopeParticleDataGS(std::span<const Particle> particles, const Vector3f& inst_pos,
                                    const ParticleRawGenSpecOp& specOp, WPGOption /*opt*/,
                                    SceneVertexArray& sv, size_t start_idx,
                                    float anc_alpha = 1.0f) {
    const auto one_size  = sv.OneSize();
    size_t     seg_count = 0;

    std::array<float, 32> storage;
    float*                data = storage.data();

    // Collect alive particle indices to connect consecutive alive ones
    // (dead particles in the middle don't break the rope chain).
    // GenGLData runs only on the render thread, so a function-local
    // thread_local retains capacity across frames safely — same
    // justification as s_medianScratch a few lines below.  After the
    // first warm frame, reserve() is a no-op and no allocation occurs.
    static thread_local std::vector<size_t> alive;
    alive.clear();
    alive.reserve(particles.size());
    for (size_t i = 0; i < particles.size(); i++) {
        if (ParticleModify::LifetimeOk(particles[i])) alive.push_back(i);
    }

    float trail_length = (float)alive.size();

    // Per-particle positions; they feed the segment lengths, the outlier
    // guard and each segment's endpoints.  resize() on shrink keeps capacity;
    // on grow it default-constructs new tail elements which the write loop
    // immediately overwrites — identical observable
    // semantics to `std::vector<Vector3f> positions(n)`.
    static thread_local std::vector<Vector3f> positions;
    positions.resize(alive.size());
    for (size_t i = 0; i < alive.size(); i++)
        positions[i] = Vector3f { particles[alive[i]].position } + inst_pos;

    // Reused-particle anti-trail: when a rope particle dies and respawns at a
    // different sequence position (mapsequencebetweencontrolpoints advances
    // its seq counter every spawn), the alive[] array still orders particles
    // by their storage index — so the newly-teleported slot sits between its
    // stable array neighbors and the ribbon draws a long diagonal streak to
    // its new home.  Skip segments whose length is a strong outlier vs. the
    // surrounding neighborhood.
    // Segment lengths feed the median-outlier guard below.  Same render-thread
    // ownership story as `alive` and `positions` — promoted to thread_local
    // for capacity retention; resize() preserves the existing buffer when
    // shrinking and only allocates when growing past the prior high-water.
    static thread_local std::vector<float> seg_lens;
    seg_lens.resize(alive.size() > 1 ? alive.size() - 1 : 0);
    for (size_t ai = 1; ai < alive.size(); ai++) {
        seg_lens[ai - 1] = (positions[ai] - positions[ai - 1]).norm();
    }

    // Probe slot for test_hooks: records the actual capacity of each scratch
    // vector used in this call.  Under static thread_local the capacity
    // retains the high-water across same-thread calls.
    g_lastRopeProbe.alive_capacity     = alive.capacity();
    g_lastRopeProbe.alive_data         = alive.data();
    g_lastRopeProbe.positions_capacity = positions.capacity();
    g_lastRopeProbe.positions_data     = positions.data();
    g_lastRopeProbe.seg_lens_capacity  = seg_lens.capacity();
    g_lastRopeProbe.seg_lens_data      = seg_lens.data();

    // Median over a reused scratch buffer; no per-frame `sorted` copy
    // allocation, and seg_lens is left in original order for the outlier loop
    // below.  GenGLData runs only on the render thread, so a function-local
    // thread_local retains capacity across frames safely.
    static thread_local std::vector<float> s_medianScratch;
    const float median_len = ropeSegmentMedian(seg_lens, s_medianScratch);
    // 4x median catches the respawn-jump artifact (a brand-new particle on the
    // far end of the CP line vs. its stable neighbor hops a full rope length)
    // without clipping legitimate oscillation/turbulence jitter.
    const float outlier_len = std::max(median_len * 4.0f, 1e-3f);

    for (size_t ai = 1; ai < alive.size(); ai++) {
        if (! seg_lens.empty() && seg_lens[ai - 1] > outlier_len) continue;

        const auto& pre_p = particles[alive[ai - 1]];
        const auto& p     = particles[alive[ai]];

        // Pre-discharge straight-line suppression: when a rope-particle burst
        // has just fired, every particle sits at its mapsequence CP-line
        // position with no turbulence (blendinstart > 0), so the ribbon
        // renders as a solid cable along the sword before the lightning
        // "discharges" visibly.  Alphafade ramps the alpha from 0 over the
        // same window, so skipping segments whose endpoints are still below
        // a visible alpha threshold hides the straight phase without any
        // lifetime hardcoding and naturally catches dying-phase fadeouts too.
        // Threshold picked below one frame of alphafade over a 1s lifetime
        // (1/60s * 10 = 0.017 per frame at fadeintime=0.1).
        if (std::max(pre_p.alpha, p.alpha) < 0.05f) continue;

        // WE rope-ribbon width convention: pass quarter-size so shader's
        // 2*sizeStart ribbon width comes out at p.size/2 (matches reference
        // NieR 2B thunderbolt thickness at 1440p; previously rendered 2x
        // wider than intended).
        float size_start = pre_p.size / 4.0f;
        float size_end   = p.size / 4.0f;

        float lifetime = p.lifetime;
        specOp(p, { &lifetime });
        float trail_position = (float)(ai - 1);

        Vector3f sp_pos = positions[ai - 1];
        Vector3f ep_pos = positions[ai];

        // Add lightning-like jaggedness using rotation property.
        // We use rotation.x and rotation.y as noise sources.
        // Independent jitter for start and end to make it look "alive".
        Vector3f jitter_start(pre_p.rotation[0], pre_p.rotation[1], pre_p.rotation[2]);
        Vector3f jitter_end(p.rotation[0], p.rotation[1], p.rotation[2]);

        // The vertex shader expects C_1 and C_2 to be defined as:
        // C_1 = P_0 + offset
        // C_2 = P_1 - offset
        // The vertex shader then decodes them into relative tangents (dt - offset).
        // This ensures the geometry shader generates a perfectly facing ribbon that 
        // follows the segment path while adding the desired Bezier jitter.
        Vector3f scp = sp_pos + jitter_start;
        Vector3f ecp = ep_pos - jitter_end;

        size_t offset = 0;

        // a_PositionVec4: start pos + size (start)
        std::copy_n(std::array { sp_pos[0], sp_pos[1], sp_pos[2], size_start }.data(),
                    4,
                    data + offset);
        offset += 4;
        // a_TexCoordVec4: end pos + trail_length
        std::copy_n(
            std::array { ep_pos[0], ep_pos[1], ep_pos[2], trail_length }.data(), 4, data + offset);
        offset += 4;
        // a_TexCoordVec4C1: cp start + trail_position
        std::copy_n(std::array { scp[0], scp[1], scp[2], trail_position }.data(), 4, data + offset);
        offset += 4;

        // The shader ALWAYS expects a_TexCoordVec4C2.w to contain the size of the end particle.
        // It also unconditionally reads a_TexCoordVec4C3 for the end color gradient.
        // a_TexCoordVec4C2: cp end pos + size_end
        std::copy_n(std::array { ecp[0], ecp[1], ecp[2], size_end }.data(), 4, data + offset);
        offset += 4;
        // a_TexCoordVec4C3: color_end (ancestor-alpha inherit)
        std::copy_n(
            std::array { p.color[0], p.color[1], p.color[2], p.alpha * anc_alpha }.data(),
            4,
            data + offset);
        offset += 4;

        // a_Color (start color, ancestor-alpha inherit)
        std::copy_n(std::array { pre_p.color[0],
                                 pre_p.color[1],
                                 pre_p.color[2],
                                 pre_p.alpha * anc_alpha }
                        .data(),
                    4,
                    data + offset);

        if (! sv.SetVertexs(start_idx + seg_count, { data, one_size })) {
            logGSVertexCapacityOverflow(
                "GenRopeParticleDataGS", start_idx + seg_count, vertexCapacityCount(sv));
            break;
        }
        seg_count++;
    }
    return seg_count;
}

// Spritetrail: each particle's trail history rendered as mini-rope segments
inline size_t GenSpriteTrailData(std::span<const std::unique_ptr<ParticleInstance>> instances,
                                 const ParticleRawGenSpecOp& /*specOp*/, WPGOption opt,
                                 SceneVertexArray& sv) noexcept {
    std::array<float, 32 * 4> storage;
    float*                    data = storage.data();

    const auto one_size   = sv.OneSize();
    const auto totle_size = one_size * 4;
    size_t     total_segs = 0;

    for (const auto& inst : instances) {
        if (inst->IsNoLiveParticle()) continue;
        const float anc_alpha = AncestorAlphaFactor(*inst);

        auto  particles = inst->Particles();
        auto& trails    = inst->TrailHistories();
        auto  inst_pos  = inst->GetBoundedData().pos;

        for (size_t pi = 0; pi < particles.size(); pi++) {
            const auto& p = particles[pi];
            if (! ParticleModify::LifetimeOk(p)) continue;
            if (pi >= trails.size()) continue;

            const auto& trail  = trails[pi];
            u32         active = trail.ActiveCount();
            if (active < 2) continue;

            float trail_length = (float)active;

            // Trail vertex alpha = current head alpha × ancestor alpha (no
            // per-segment captured alpha multiplier).  Captured tp.alpha was
            // ~p.alpha at trail-push time, so `tp.alpha * live_alpha` squared
            // the dim for any particle whose peak alpha is < 1.0 (NieR 2B
            // magic_vortex_1 halo: peak alpha 0.12 squared to 0.014 ≈
            // invisible).  Using live_alpha alone makes the trail follow the
            // head's current alpha uniformly while still dying with the head.
            const float live_alpha = p.alpha;

            for (u32 ti = 1; ti < active; ti++) {
                const auto& tp_new = trail.At(ti - 1); // newer
                const auto& tp_old = trail.At(ti);     // older

                float    trail_position = (float)(ti - 1);
                float    size           = tp_new.size / 2.0f;
                Vector3f sp_pos         = tp_new.position + inst_pos;
                Vector3f ep_pos         = tp_old.position + inst_pos;
                Vector3f pos_vec        = ep_pos - sp_pos;

                Vector3f cp_vec =
                    AngleAxisf(p.rotation[2] + (float)M_PI / 2.0f, Vector3f::UnitZ()) *
                    Vector3f { 0.0f, size / 2.0f, 0.0f };
                if (pos_vec.norm() > 0.001f)
                    cp_vec = pos_vec.normalized().dot(cp_vec) > 0 ? cp_vec : -1.0f * cp_vec;

                Vector3f scp = sp_pos + cp_vec;
                Vector3f ecp = ep_pos - cp_vec;

                size_t offset = 0;

                // a_PositionVec4: start pos + size
                AssignVertexTimes({ data + offset, totle_size },
                                  std::array { sp_pos[0], sp_pos[1], sp_pos[2], size },
                                  4);
                offset += 4;
                // a_TexCoordVec4: end pos + trail_length
                AssignVertexTimes({ data + offset, totle_size },
                                  std::array { ep_pos[0], ep_pos[1], ep_pos[2], trail_length },
                                  4);
                offset += 4;
                // a_TexCoordVec4C1: cp start + trail_position
                AssignVertexTimes({ data + offset, totle_size },
                                  std::array { scp[0], scp[1], scp[2], trail_position },
                                  4);
                offset += 4;

                if (opt.thick_format) {
                    float size_end = tp_old.size / 2.0f;
                    // a_TexCoordVec4C2: cp end pos + size_end
                    AssignVertexTimes({ data + offset, totle_size },
                                      std::array { ecp[0], ecp[1], ecp[2], size_end },
                                      4);
                    offset += 4;
                    // a_TexCoordVec4C3: color_end (live_alpha + ancestor-alpha inherit)
                    AssignVertexTimes({ data + offset, totle_size },
                                      std::array { tp_old.color[0],
                                                   tp_old.color[1],
                                                   tp_old.color[2],
                                                   live_alpha * anc_alpha },
                                      4);
                    offset += 4;
                    // a_TexCoordC4: UV seam
                    std::array t { 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f,
                                   1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
                    AssignVertex({ data + offset, totle_size }, t, 4);
                    offset += 4;
                } else {
                    // a_TexCoordVec3C2: cp end pos
                    AssignVertexTimes(
                        { data + offset, totle_size }, std::array { ecp[0], ecp[1], ecp[2] }, 4);
                    offset += 4;
                    // a_TexCoordC3
                    std::array t { 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 0.0f,
                                   1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
                    AssignVertex({ data + offset, totle_size }, t, 4);
                    offset += 4;
                }

                // a_Color (live_alpha + ancestor-alpha inherit)
                AssignVertexTimes({ data + offset, totle_size },
                                  std::array { tp_new.color[0],
                                               tp_new.color[1],
                                               tp_new.color[2],
                                               live_alpha * anc_alpha },
                                  4);

                sv.SetVertexs(total_segs * 4, { data, totle_size });
                total_segs++;
            }
        }
    }
    return total_segs;
}

// GS spritetrail: 1 vertex per trail segment
inline size_t GenSpriteTrailDataGS(std::span<const std::unique_ptr<ParticleInstance>> instances,
                                   const ParticleRawGenSpecOp& /*specOp*/, WPGOption opt,
                                   SceneVertexArray& sv) noexcept {
    const auto            one_size   = sv.OneSize();
    size_t                total_segs = 0;
    std::array<float, 32> storage;
    float*                data = storage.data();

    static int s_gen_log_counter = 0;
    bool       do_log            = (s_gen_log_counter++ % 6000 == 1);

    for (const auto& inst : instances) {
        if (inst->IsNoLiveParticle()) continue;
        const float anc_alpha = AncestorAlphaFactor(*inst);

        auto  particles = inst->Particles();
        auto& trails    = inst->TrailHistories();
        auto  inst_pos  = inst->GetBoundedData().pos;

        for (size_t pi = 0; pi < particles.size(); pi++) {
            const auto& p = particles[pi];
            if (! ParticleModify::LifetimeOk(p)) continue;
            if (pi >= trails.size()) continue;

            const auto& trail  = trails[pi];
            u32         active = trail.ActiveCount();
            if (active < 2) continue;

            float trail_length = (float)active;

            // Linear alpha fade along the trail: head (newest) stays bright,
            // tail (oldest) fades to transparent.  Without this the trail is a
            // uniformly bright line that just vanishes at the tail — matches WE
            // Windows behaviour, which fades the per-vertex alpha along trail index.
            const float fade_denom = active > 1 ? (float)(active - 1) : 1.0f;
            // Trail vertex alpha = current head alpha × per-segment spatial
            // fade × ancestor alpha (no per-segment captured alpha multiplier).
            // Captured tp.alpha was ~p.alpha at trail-push time, so
            // `tp.alpha * live_alpha` squared the dim for any particle whose
            // peak alpha is < 1.0 (NieR 2B magic_vortex_1 halo: peak alpha
            // 0.12 squared to 0.014 ≈ invisible).  Using live_alpha alone
            // keeps the head bright and the trail dies with it.
            const float live_alpha = p.alpha;

            for (u32 ti = 1; ti < active; ti++) {
                const auto& tp_new = trail.At(ti - 1);
                const auto& tp_old = trail.At(ti);

                // Per-endpoint fade (0 = oldest endpoint, 1 = newest endpoint)
                const float fade_new = 1.0f - (float)(ti - 1) / fade_denom;
                const float fade_old = 1.0f - (float)ti / fade_denom;

                float    trail_position = (float)(ti - 1);
                float    size           = tp_new.size / 2.0f;
                Vector3f sp_pos         = tp_new.position + inst_pos;
                Vector3f ep_pos         = tp_old.position + inst_pos;
                Vector3f pos_vec        = ep_pos - sp_pos;

                Vector3f cp_vec =
                    AngleAxisf(p.rotation[2] + (float)M_PI / 2.0f, Vector3f::UnitZ()) *
                    Vector3f { 0.0f, size / 2.0f, 0.0f };
                if (pos_vec.norm() > 0.001f)
                    cp_vec = pos_vec.normalized().dot(cp_vec) > 0 ? cp_vec : -1.0f * cp_vec;

                Vector3f scp = sp_pos + cp_vec;
                Vector3f ecp = ep_pos - cp_vec;

                size_t offset = 0;

                // a_PositionVec4: start pos + size
                std::copy_n(
                    std::array { sp_pos[0], sp_pos[1], sp_pos[2], size }.data(), 4, data + offset);
                offset += 4;
                // a_TexCoordVec4: end pos + trail_length
                std::copy_n(std::array { ep_pos[0], ep_pos[1], ep_pos[2], trail_length }.data(),
                            4,
                            data + offset);
                offset += 4;
                // a_TexCoordVec4C1: cp start + trail_position
                std::copy_n(
                    std::array { scp[0], scp[1], scp[2], trail_position }.data(), 4, data + offset);
                offset += 4;

                if (opt.thick_format) {
                    float size_end = tp_old.size / 2.0f;
                    // a_TexCoordVec4C2: cp end pos + size_end
                    std::copy_n(
                        std::array { ecp[0], ecp[1], ecp[2], size_end }.data(), 4, data + offset);
                    offset += 4;
                    // a_TexCoordVec4C3: color_end (older endpoint, fades toward tail;
                    // live_alpha + ancestor-alpha inherit)
                    std::copy_n(std::array { tp_old.color[0],
                                             tp_old.color[1],
                                             tp_old.color[2],
                                             fade_old * live_alpha * anc_alpha }
                                    .data(),
                                4,
                                data + offset);
                    offset += 4;
                } else {
                    // a_TexCoordVec3C2: cp end pos
                    std::copy_n(
                        std::array { ecp[0], ecp[1], ecp[2], 0.0f }.data(), 4, data + offset);
                    offset += 4;
                }

                // a_Color (newer endpoint, fades toward head but stays brightest;
                // live_alpha + ancestor-alpha inherit)
                std::copy_n(std::array { tp_new.color[0],
                                         tp_new.color[1],
                                         tp_new.color[2],
                                         fade_new * live_alpha * anc_alpha }
                                .data(),
                            4,
                            data + offset);

                if (! sv.SetVertexs(total_segs, { data, one_size })) {
                    logGSVertexCapacityOverflow(
                        "GenSpriteTrailDataGS", total_segs, vertexCapacityCount(sv));
                    return total_segs;
                }
                total_segs++;
            }
        }
    }
    if (do_log && total_segs > 0) {
        LOG_INFO("GenSpriteTrailDataGS: total_segs=%zu one_size=%zu", total_segs, one_size);
    }
    return total_segs;
}

// A packed 16-bit index cannot name a vertex past 65535, and every quad eats
// four vertices, so this is the last quad such an index buffer can reach.
constexpr usize kMaxPackedU16Quads = 65536 / 4;

// Writes the six indices (two triangles) of every quad in
// [first_quad, quad_count) and returns how many quads the index buffer can
// actually address.  Quads past that are dropped rather than wrapped — a
// wrapped 16-bit index quietly re-points a quad at the first particle's
// vertices, which is how an over-full particle system used to smear trails
// across the wrong sprites.
inline usize updateIndexArray(usize first_quad, usize quad_count,
                              SceneIndexArray& iarray) noexcept {
    constexpr usize single_size = 6;
    const usize     reach       = std::min(quad_count, kMaxPackedU16Quads);

    if (quad_count > kMaxPackedU16Quads) {
        // The overshoot lasts as long as those particles do, so this would
        // fire every frame.  Throttled, but never dropped.
        static std::atomic<u64> s_reports { 0 };
        if (s_reports.fetch_add(1, std::memory_order_relaxed) % 600 == 0) {
            LOG_ERROR("particle mesh wants %zu quads but 16-bit indices only reach %zu; "
                      "the remaining particles are not drawn",
                      quad_count,
                      kMaxPackedU16Quads);
        }
    }
    if (first_quad >= reach) return reach;

    const uint16_t cv = (uint16_t)(first_quad * 4);

    std::array<uint16_t, single_size> single;
    // 0 1 3
    // 1 2 3
    single[0] = cv;
    single[1] = cv + 1;
    single[2] = cv + 3;
    single[3] = cv + 1;
    single[4] = cv + 2;
    single[5] = cv + 3;
    // every particle
    for (usize i = first_quad; i < reach; i++) {
        iarray.AssignHalf(i * single_size, single);
        for (auto& x : single) x += 4;
    }
    return reach;
}
} // namespace

void WPParticleRawGener::GenGLData(std::span<const std::unique_ptr<ParticleInstance>> instances,
                                   SceneMesh& mesh, ParticleRawGenSpecOp& specOp) {
    auto& sv = mesh.GetVertexArray(0);

    WPGOption opt;
    opt.thick_format    = sv.GetOption(WE_CB_THICK_FORMAT);
    opt.geometry_shader = sv.GetOption(WE_CB_GEOMETRY_SHADER);

    usize particle_num { 0 };

    if (sv.GetOption(WE_PRENDER_SPRITETRAIL)) {
        if (opt.geometry_shader) {
            particle_num = GenSpriteTrailDataGS(instances, specOp, opt, sv);
            sv.SetRenderVertexCount(std::min(particle_num, vertexCapacityCount(sv)));
        } else {
            particle_num = GenSpriteTrailData(instances, specOp, opt, sv);
        }
        static int s_st_log = 0;
        if (++s_st_log % 6000 == 1) {
            LOG_INFO("spritetrail GenGLData: segs=%zu instances=%zu gs=%d",
                     particle_num,
                     instances.size(),
                     (int)opt.geometry_shader);
        }
    } else if (sv.GetOption(WE_PRENDER_ROPE)) {
        if (opt.geometry_shader) {
            // GS path: 1 vertex per segment, no index buffer
            const usize max_verts = vertexCapacityCount(sv);
            for (const auto& inst : instances) {
                if (inst->IsNoLiveParticle()) continue;
                if (particle_num >= max_verts) break;
                particle_num += GenRopeParticleDataGS(inst->Particles(),
                                                      inst->GetBoundedData().pos,
                                                      specOp,
                                                      opt,
                                                      sv,
                                                      particle_num,
                                                      AncestorAlphaFactor(*inst));
            }
            sv.SetRenderVertexCount(std::min(particle_num, max_verts));
        } else {
            for (const auto& inst : instances) {
                if (inst->IsNoLiveParticle()) continue;
                particle_num += GenRopeParticleData(inst->Particles(),
                                                    inst->GetBoundedData().pos,
                                                    specOp,
                                                    opt,
                                                    sv,
                                                    particle_num,
                                                    AncestorAlphaFactor(*inst));
            }
        }
    } else {
        if (opt.geometry_shader) {
            particle_num += GenParticleDataGS(instances, specOp, opt, sv);
            sv.SetRenderVertexCount(std::min(particle_num, vertexCapacityCount(sv)));
            static int s_gs_sprite_log = 0;
            if (++s_gs_sprite_log % 600 == 1) {
                LOG_INFO("GenParticleDataGS: particle_num=%zu instances=%zu one_size=%zu thick=%d",
                         particle_num,
                         instances.size(),
                         sv.OneSize(),
                         (int)opt.thick_format);
            }
        } else {
            particle_num += GenParticleData(instances, specOp, opt, sv);
        }
    }

    if (! opt.geometry_shader) {
        auto& si       = mesh.GetIndexArray(0);
        usize indexNum = (si.DataCount() * 2) / 6;
        usize drawable = particle_num;
        if (particle_num > indexNum) {
            drawable = updateIndexArray(indexNum, particle_num, si);
        }
        // Draw only what got indexed, so a clamped frame ends on a real quad
        // instead of trailing off into never-written index slots.
        si.SetRenderDataCount(drawable * 6 / 2);
    }
}

namespace wallpaper::test_hooks
{

RopeScratchProbe GetLastRopeScratchProbe() noexcept {
    return g_lastRopeProbe;
}

std::size_t TestGenRopeParticleData(std::span<const Particle> particles,
                                    const Eigen::Vector3f& inst_pos, SceneVertexArray& sv,
                                    std::size_t start_idx, float anc_alpha) {
    WPGOption                                          opt {};
    static const ParticleRawGenSpecOp                  s_noop_specOp =
        [](const Particle&, const ParticleRawGenSpec&) {};
    return GenRopeParticleData(particles, inst_pos, s_noop_specOp, opt, sv, start_idx, anc_alpha);
}

std::size_t TestGenRopeParticleDataGS(std::span<const Particle> particles,
                                      const Eigen::Vector3f& inst_pos, SceneVertexArray& sv,
                                      std::size_t start_idx, float anc_alpha) {
    WPGOption                                          opt {};
    static const ParticleRawGenSpecOp                  s_noop_specOp =
        [](const Particle&, const ParticleRawGenSpec&) {};
    return GenRopeParticleDataGS(particles, inst_pos, s_noop_specOp, opt, sv, start_idx, anc_alpha);
}

std::size_t TestUpdateIndexArray(std::size_t first_quad, std::size_t quad_count,
                                 SceneIndexArray& iarray) noexcept {
    return updateIndexArray(first_quad, quad_count, iarray);
}

std::size_t MaxU16QuadCount() noexcept { return kMaxPackedU16Quads; }

} // namespace wallpaper::test_hooks
