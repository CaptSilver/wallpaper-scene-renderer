#include "WPParticleObject.h"

#include "Utils/Logging.h"
#include "Fs/VFS.h"
#include "Core/StringHelper.hpp"

using namespace wallpaper::wpscene;

bool ParticleChild::FromJson(const nlohmann::json& json, fs::VFS& vfs) {
    GET_JSON_NAME_VALUE(json, "name", name);
    GET_JSON_NAME_VALUE(json, "type", type);

    if (name.empty()) {
        return false;
    }

    GET_JSON_NAME_VALUE_NOWARN(json, "maxcount", maxcount);
    if (maxcount < 1) {
        LOG_ERROR(
            "particle child '%s' has invalid maxcount %d (< 1), skipping", name.c_str(), maxcount);
        return false;
    }

    nlohmann::json jParticle;
    if (! PARSE_JSON(fs::GetFileContentBounded(vfs, "/assets/" + name, kMaxJsonBytes), jParticle))
        return false;

    if (! obj.FromJson(jParticle, vfs)) return false;

    GET_JSON_NAME_VALUE_NOWARN(json, "controlpointstartindex", controlpointstartindex);
    GET_JSON_NAME_VALUE_NOWARN(json, "probability", probability);

    GET_JSON_NAME_VALUE_NOWARN(json, "origin", origin);
    GET_JSON_NAME_VALUE_NOWARN(json, "scale", scale);
    GET_JSON_NAME_VALUE_NOWARN(json, "angles", angles);
    return true;
}

bool ParticleControlpoint::FromJson(const nlohmann::json& json) {
    GET_JSON_NAME_VALUE(json, "id", id);

    uint32_t _raw_flags { 0 };
    GET_JSON_NAME_VALUE_NOWARN(json, "flags", _raw_flags);
    flags = EFlags(_raw_flags);

    // Distinguish `offset: null` (unassigned CP slot) from `offset: "0 0 0"` (explicit
    // origin).  The WE editor emits null for CPs the author never touched; downstream
    // CP resolution needs the distinction to know whether to substitute a bounded
    // parent-particle position.
    offset_is_null = json.contains("offset") && json.at("offset").is_null();
    GET_JSON_NAME_VALUE_NOWARN(json, "offset", offset);
    GET_JSON_NAME_VALUE_NOWARN(json, "parentcontrolpoint", parentcontrolpoint);
    return true;
};

bool ParticleRender::FromJson(const nlohmann::json& json) {
    GET_JSON_NAME_VALUE(json, "name", name);

    if (name == "ropetrail") {
        GET_JSON_NAME_VALUE_NOWARN(json, "subdivision", subdivision);
        GET_JSON_NAME_VALUE_NOWARN(json, "length", length);
        GET_JSON_NAME_VALUE_NOWARN(json, "maxlength", maxlength);
    } else if (name == "spritetrail") {
        GET_JSON_NAME_VALUE_NOWARN(json, "length", length);
        GET_JSON_NAME_VALUE_NOWARN(json, "maxlength", maxlength);
    } else if (sstart_with(name, "rope")) {
        GET_JSON_NAME_VALUE_NOWARN(json, "subdivision", subdivision);
    }
    return true;
}

bool Emitter::FromJson(const nlohmann::json& json) {
    GET_JSON_NAME_VALUE(json, "name", name);
    GET_JSON_NAME_VALUE(json, "id", id);

    GET_JSON_NAME_VALUE_NOWARN(json, "speedmin", speedmin);
    GET_JSON_NAME_VALUE_NOWARN(json, "speedmax", speedmax);
    GET_JSON_NAME_VALUE_NOWARN(json, "instantaneous", instantaneous);
    GET_JSON_NAME_VALUE_NOWARN(json, "distancemax", distancemax);
    GET_JSON_NAME_VALUE_NOWARN(json, "distancemin", distancemin);
    GET_JSON_NAME_VALUE_NOWARN(json, "rate", rate);
    GET_JSON_NAME_VALUE_NOWARN(json, "directions", directions);
    GET_JSON_NAME_VALUE_NOWARN(json, "origin", origin);
    GET_JSON_NAME_VALUE_NOWARN(json, "sign", sign);
    GET_JSON_NAME_VALUE_NOWARN(json, "audioprocessingmode", audioprocessingmode);

    // Optional WE-shape audio keys: only flip the authored flag when at least
    // one is present in the JSON.  GET_JSON_NAME_VALUE_NOWARN silently leaves
    // defaults in place when keys are absent, so we check `contains` to detect
    // author intent.
    if (json.contains("audioprocessingfrequencystart")) {
        GET_JSON_NAME_VALUE(json, "audioprocessingfrequencystart", audioprocessingfrequencystart);
        audio_we_shape_authored = true;
    }
    if (json.contains("audioprocessingfrequencyend")) {
        GET_JSON_NAME_VALUE(json, "audioprocessingfrequencyend", audioprocessingfrequencyend);
        audio_we_shape_authored = true;
    }
    if (json.contains("audioprocessingbounds")) {
        GET_JSON_NAME_VALUE(json, "audioprocessingbounds", audioprocessingbounds);
        audio_we_shape_authored = true;
    }
    if (json.contains("audioprocessingexponent")) {
        GET_JSON_NAME_VALUE(json, "audioprocessingexponent", audioprocessingexponent);
        audio_we_shape_authored = true;
    }
    if (json.contains("audioprocessing")) {
        GET_JSON_NAME_VALUE(json, "audioprocessing", audioprocessing);
        audio_we_shape_authored = true;
    }

    GET_JSON_NAME_VALUE_NOWARN(json, "controlpoint", controlpoint);

    if (controlpoint >= 8) LOG_ERROR("wrong controlpoint %d", controlpoint);
    controlpoint = controlpoint % 8; // limited to 0-7

    GET_JSON_NAME_VALUE_NOWARN(json, "minperiodicdelay", minperiodicdelay);
    GET_JSON_NAME_VALUE_NOWARN(json, "maxperiodicdelay", maxperiodicdelay);
    GET_JSON_NAME_VALUE_NOWARN(json, "minperiodicduration", minperiodicduration);
    GET_JSON_NAME_VALUE_NOWARN(json, "maxperiodicduration", maxperiodicduration);
    GET_JSON_NAME_VALUE_NOWARN(json, "maxtoemitperperiod", maxtoemitperperiod);
    GET_JSON_NAME_VALUE_NOWARN(json, "duration", duration);

    uint32_t _raw_flags { 0 };
    GET_JSON_NAME_VALUE_NOWARN(json, "flags", _raw_flags);
    flags = EFlags(_raw_flags);

    std::transform(sign.begin(), sign.end(), sign.begin(), [](int32_t v) {
        if (v != 0)
            return v / std::abs(v);
        else
            return 0;
    });
    return true;
}

bool ParticleInstanceoverride::FromJosn(const nlohmann::json& json) {
    enabled = true;
    GET_JSON_NAME_VALUE_NOWARN(json, "alpha", alpha);
    GET_JSON_NAME_VALUE_NOWARN(json, "brightness", brightness);
    GET_JSON_NAME_VALUE_NOWARN(json, "size", size);
    GET_JSON_NAME_VALUE_NOWARN(json, "lifetime", lifetime);
    GET_JSON_NAME_VALUE_NOWARN(json, "rate", rate);
    GET_JSON_NAME_VALUE_NOWARN(json, "speed", speed);
    GET_JSON_NAME_VALUE_NOWARN(json, "count", count);
    if (json.contains("color")) {
        GET_JSON_NAME_VALUE(json, "color", color);
        overColor = true;
    } else if (json.contains("colorn")) {
        GET_JSON_NAME_VALUE(json, "colorn", colorn);
        overColorn = true;
    }
    // Parse controlpoint overrides (controlpoint0 through controlpoint7) and their
    // companion angle overrides (controlpointangle0 through controlpointangle7).  The
    // angle component is independent of the offset: a CP may have its orientation
    // overridden without moving its position (NieR 2B's obj 716/722 set cp1 + angle1;
    // obj 113 does the same).
    for (int i = 0; i < 8; i++) {
        std::string offsetKey = "controlpoint" + std::to_string(i);
        if (json.contains(offsetKey)) {
            GET_JSON_NAME_VALUE(json, offsetKey.c_str(), controlpointOverrides[i].offset);
            controlpointOverrides[i].active = true;
        }
        std::string angleKey = "controlpointangle" + std::to_string(i);
        if (json.contains(angleKey)) {
            GET_JSON_NAME_VALUE(json, angleKey.c_str(), controlpointOverrides[i].angles);
            controlpointOverrides[i].anglesActive = true;
        }
    }
    return true;
};

bool Particle::FromJson(const nlohmann::json& json, fs::VFS& vfs) {
    if (! json.contains("emitter")) {
        LOG_ERROR("particle no emitter");
        return false;
    }
    for (const auto& el : json.at("emitter")) {
        Emitter emi;
        emi.FromJson(el);
        emitters.push_back(emi);
    }
    if (json.contains("renderer")) {
        for (const auto& el : json.at("renderer")) {
            ParticleRender pr;
            pr.FromJson(el);
            renderers.push_back(pr);
        }
    }
    // add sprite if no renderers (only when key missing, not when explicitly empty)
    if (renderers.empty() && ! json.contains("renderer")) {
        ParticleRender pr;
        pr.name = "sprite";
        renderers.push_back(pr);
    }
    if (json.contains("initializer")) {
        for (const auto& el : json.at("initializer")) {
            initializers.push_back(el);
        }
    }
    if (json.contains("operator")) {
        for (const auto& el : json.at("operator")) {
            operators.push_back(el);
        }
    }
    if (json.contains("controlpoint")) {
        for (const auto& el : json.at("controlpoint")) {
            ParticleControlpoint pc;
            pc.FromJson(el);
            controlpoints.push_back(pc);
        }
    }

    if (json.contains("children")) {
        for (const auto& el : json.at("children")) {
            ParticleChild child;
            if (child.FromJson(el, vfs)) {
                children.push_back(child);
            }
        }
    }
    if (json.contains("material")) {
        std::string matPath;
        GET_JSON_NAME_VALUE(json, "material", matPath);
        nlohmann::json jMat;
        if (! PARSE_JSON(fs::GetFileContentBounded(vfs, "/assets/" + matPath, kMaxJsonBytes),
                         jMat))
            return false;
        material.FromJson(jMat);
    } else {
        LOG_ERROR("particle object no material");
        return false;
    }

    GET_JSON_NAME_VALUE_NOWARN(json, "animationmode", animationmode);
    GET_JSON_NAME_VALUE_NOWARN(json, "sequencemultiplier", sequencemultiplier);
    GET_JSON_NAME_VALUE(json, "maxcount", maxcount);
    GET_JSON_NAME_VALUE(json, "starttime", starttime);

    uint32_t rawflags { 0 };
    GET_JSON_NAME_VALUE_NOWARN(json, "flags", rawflags);
    flags = EFlags(rawflags);

    return true;
}

bool WPParticleObject::FromJson(const nlohmann::json& json, fs::VFS& vfs) {
    GET_JSON_NAME_VALUE(json, "particle", particle);
    GET_JSON_NAME_VALUE_LIVE_NOWARN(json, "visible", visible);

    GET_JSON_NAME_VALUE_NOWARN(json, "name", name);
    GET_JSON_NAME_VALUE_NOWARN(json, "id", id);
    GET_JSON_NAME_VALUE_NOWARN(json, "parent", parent_id);
    GET_JSON_NAME_VALUE(json, "origin", origin);
    GET_JSON_NAME_VALUE(json, "angles", angles);
    GET_JSON_NAME_VALUE(json, "scale", scale);
    GET_JSON_NAME_VALUE_NOWARN(json, "parallaxDepth", parallaxDepth);
    GET_JSON_NAME_VALUE_NOWARN(json, "disablepropagation", disablepropagation);

    if (json.contains("instanceoverride") && ! json.at("instanceoverride").is_null()) {
        instanceoverride.FromJosn(json.at("instanceoverride"));
    }

    nlohmann::json jParticle;
    if (! PARSE_JSON(fs::GetFileContentBounded(vfs, "/assets/" + particle, kMaxJsonBytes),
                     jParticle))
        return false;
    if (! particleObj.FromJson(jParticle, vfs)) return false;
    return true;
}
