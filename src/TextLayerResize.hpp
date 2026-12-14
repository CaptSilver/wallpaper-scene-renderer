#pragma once
#include <string>

#include "CardMesh.hpp"
#include "Scene/Scene.h"
#include "SpecTexs.hpp"
#include "TextCardGeometry.hpp"

namespace wallpaper
{

inline CardStripArrays TextCardArrays(const TextCardGeometry& g) {
    return FlattenCardStrip(CardStrip(g.left, g.right, g.bottom, g.top, g.u0, g.u1, g.v0, g.v1));
}

// The vertex array of a text card: position and texcoord, same layout as a
// GenCardMesh card.
inline SceneVertexArray MakeTextCardVertices(const TextCardGeometry& g) {
    const auto       card = TextCardArrays(g);
    SceneVertexArray vertex({ { WE_IN_POSITION.data(), VertexType::FLOAT3 },
                              { WE_IN_TEXCOORD.data(), VertexType::FLOAT2 } },
                            4);
    vertex.SetVertex(WE_IN_POSITION, card.position);
    vertex.SetVertex(WE_IN_TEXCOORD, card.texcoord);
    return vertex;
}

inline void WriteTextCard(SceneMesh& mesh, const TextCardGeometry& g) {
    mesh.AddVertexArray(MakeTextCardVertices(g));
}

// Where a box-canvas layer's card sits for its current plan and alignment.
inline TextCardGeometry TextCardOf(const TextLayerInfo& tl, const TextCanvasPlan& plan) {
    return ComputeTextCardGeometry(tl.halign,
                                   tl.valign,
                                   static_cast<float>(plan.unitsW),
                                   static_cast<float>(plan.unitsH),
                                   static_cast<float>(plan.marginX),
                                   static_cast<float>(plan.marginY));
}

// Rewrites the layer's card in place for `plan`: the vertices keep their count
// and the mesh its identity, so passes that already hold it only need the
// vertex data re-uploaded.  Also refreshes the texture resolution the base
// material was built with.  False when the layer has no card to rewrite.
inline bool ApplyTextCanvasToNode(TextLayerInfo& tl, const TextCanvasPlan& plan) {
    if (tl.node == nullptr) return false;
    SceneMesh* mesh = tl.node->Mesh();
    if (mesh == nullptr || mesh->VertexCount() == 0) return false;

    const auto card = TextCardArrays(TextCardOf(tl, plan));
    auto&      va   = mesh->GetVertexArray(0);
    if (! va.SetVertex(WE_IN_POSITION, card.position) ||
        ! va.SetVertex(WE_IN_TEXCOORD, card.texcoord))
        return false;

    if (auto* material = mesh->Material()) {
        auto&       cs = material->customShader;
        const float res[4] { static_cast<float>(plan.texW),
                             static_cast<float>(plan.texH),
                             static_cast<float>(plan.texW),
                             static_cast<float>(plan.texH) };
        cs.constValues[std::string(WE_GLTEX_RESOLUTION_NAMES[0])] =
            ShaderValue(std::span<const float> { res, 4 });
        cs.constValuesDirty = true;
    }
    return true;
}

} // namespace wallpaper
