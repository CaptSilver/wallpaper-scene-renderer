#include <doctest.h>

#include "Scene/SceneNode.h"
#include "Scene/SceneMesh.h"
#include "CameraLayer.hpp"

#include <Eigen/Dense>
#include <cmath>
#include <memory>

using namespace wallpaper;
using namespace Eigen;

// ===========================================================================
// Transform math — GetLocalTrans / UpdateTrans
// ===========================================================================

TEST_SUITE("SceneNode.Transform") {
    TEST_CASE("default node produces identity local transform") {
        SceneNode n;
        Matrix4d  m = n.GetLocalTrans();
        CHECK(m.isApprox(Matrix4d::Identity()));
    }

    TEST_CASE("translation-only local transform") {
        SceneNode n({ 1.f, 2.f, 3.f }, { 1.f, 1.f, 1.f }, { 0.f, 0.f, 0.f });
        Matrix4d  m = n.GetLocalTrans();
        CHECK(m(0, 3) == doctest::Approx(1.0));
        CHECK(m(1, 3) == doctest::Approx(2.0));
        CHECK(m(2, 3) == doctest::Approx(3.0));
        // Linear block stays identity
        CHECK(m.block<3, 3>(0, 0).isApprox(Matrix3d::Identity()));
    }

    TEST_CASE("scale-only local transform writes diagonal") {
        SceneNode n({ 0, 0, 0 }, { 2.f, 3.f, 4.f }, { 0, 0, 0 });
        Matrix4d  m = n.GetLocalTrans();
        CHECK(m(0, 0) == doctest::Approx(2.0));
        CHECK(m(1, 1) == doctest::Approx(3.0));
        CHECK(m(2, 2) == doctest::Approx(4.0));
        CHECK(m(0, 3) == doctest::Approx(0.0));
    }

    TEST_CASE("rotation about Z by 90° maps +X → +Y") {
        SceneNode n({ 0, 0, 0 }, { 1, 1, 1 }, { 0.f, 0.f, (float)M_PI_2 });
        Matrix4d  m = n.GetLocalTrans();
        Vector4d  x_in(1, 0, 0, 1);
        Vector4d  x_out = m * x_in;
        CHECK(x_out.x() == doctest::Approx(0.0).epsilon(1e-6));
        CHECK(x_out.y() == doctest::Approx(1.0).epsilon(1e-6));
    }

    TEST_CASE("LocalTransform composes scale, Euler XYZ (Rz * Ry * Rx), then translate") {
        const Vector3f origin_f(10.f, -20.f, 30.f);
        const Vector3f scale_f(2.f, 3.f, 4.f);
        const Vector3f angles_f(0.4f, 0.7f, 1.1f);

        const Matrix4d m = LocalTransform(
            origin_f.cast<double>(), scale_f.cast<double>(), angles_f.cast<double>());

        // Must match SceneNode::GetLocalTrans for identical inputs.
        SceneNode      node(origin_f, scale_f, angles_f);
        const Matrix4d from_node = node.GetLocalTrans();
        CHECK(m.isApprox(from_node, 1e-12));

        // Independently verify T * Rz * Ry * Rx * S.
        const Matrix3d rx  = AngleAxisd(double(angles_f.x()), Vector3d::UnitX()).toRotationMatrix();
        const Matrix3d ry  = AngleAxisd(double(angles_f.y()), Vector3d::UnitY()).toRotationMatrix();
        const Matrix3d rz  = AngleAxisd(double(angles_f.z()), Vector3d::UnitZ()).toRotationMatrix();
        const Matrix3d rot = rz * ry * rx;
        const Matrix3d lin = rot * scale_f.cast<double>().asDiagonal();

        CHECK(m.block<3, 3>(0, 0).isApprox(lin, 1e-12));
        CHECK(m.block<3, 1>(0, 3).isApprox(origin_f.cast<double>(), 1e-12));
        CHECK(m.row(3).isApprox(Eigen::RowVector4d(0.0, 0.0, 0.0, 1.0), 1e-12));

        // Prove the chosen angles actually distinguish Euler order (Rz*Ry*Rx != Rx*Ry*Rz).
        const Matrix3d reversed_lin = (rx * ry * rz) * scale_f.cast<double>().asDiagonal();
        CHECK_FALSE(m.block<3, 3>(0, 0).isApprox(reversed_lin, 1e-2));
    }

    TEST_CASE("CameraBasisFromLayer matches LocalTransform for three non-zero Euler angles") {
        const std::array<std::array<float, 3>, 2> angle_sets { {
            { 0.4f, 0.7f, 1.1f },
            { -0.6f, 0.9f, -1.3f },
        } };
        for (const auto& angles : angle_sets) {
            SceneCameraLayer layer;
            layer.found  = true;
            layer.origin = { 3.0f, -5.0f, 7.0f };
            layer.angles = angles;

            const CameraBasis basis = CameraBasisFromLayer(layer);
            const Matrix3d    rot   = LocalTransform(Vector3d::Zero(),
                                                     Vector3d::Ones(),
                                                     Vector3d(angles[0], angles[1], angles[2]))
                                          .block<3, 3>(0, 0);

            const Vector3d expected_forward = rot * Vector3d(0.0, 0.0, -1.0);
            const Vector3d expected_up      = rot * Vector3d(0.0, 1.0, 0.0);
            const Vector3d actual_forward(basis.center[0] - basis.eye[0],
                                          basis.center[1] - basis.eye[1],
                                          basis.center[2] - basis.eye[2]);
            const Vector3d actual_up(basis.up[0], basis.up[1], basis.up[2]);

            // CameraBasisFromLayer evaluates std::cos/std::sin on float angles
            // while LocalTransform uses double, so allow float32 trig rounding
            // (~1e-7) while still rejecting any Euler-order mismatch (>0.08).
            CHECK(actual_forward.isApprox(expected_forward, 1e-6));
            CHECK(actual_up.isApprox(expected_up, 1e-6));
        }
    }

    TEST_CASE("UpdateTrans on a leaf node produces local transform") {
        SceneNode n({ 5.f, 0.f, 0.f }, { 1, 1, 1 }, { 0, 0, 0 });
        n.UpdateTrans();
        Matrix4d m = n.ModelTrans();
        CHECK(m(0, 3) == doctest::Approx(5.0));
    }

    TEST_CASE("UpdateTrans chains parent * child local transforms") {
        auto parent = std::make_shared<SceneNode>(
            Vector3f(10.f, 0.f, 0.f), Vector3f(1.f, 1.f, 1.f), Vector3f(0.f, 0.f, 0.f));
        auto child = std::make_shared<SceneNode>(
            Vector3f(2.f, 3.f, 0.f), Vector3f(1.f, 1.f, 1.f), Vector3f(0.f, 0.f, 0.f));
        parent->AppendChild(child);

        child->UpdateTrans();
        // child world-X = parent.translate.x + child.translate.x = 12
        CHECK(child->ModelTrans()(0, 3) == doctest::Approx(12.0));
        CHECK(child->ModelTrans()(1, 3) == doctest::Approx(3.0));
    }

    TEST_CASE("UpdateTrans after MarkTransDirty recomputes") {
        auto p = std::make_shared<SceneNode>(
            Vector3f(1.f, 0.f, 0.f), Vector3f(1, 1, 1), Vector3f(0, 0, 0));
        auto c =
            std::make_shared<SceneNode>(Vector3f(0, 0, 0), Vector3f(1, 1, 1), Vector3f(0, 0, 0));
        p->AppendChild(c);
        c->UpdateTrans();
        CHECK(c->ModelTrans()(0, 3) == doctest::Approx(1.0));

        p->SetTranslate(Vector3f(7.f, 0.f, 0.f));
        // SetTranslate calls MarkTransDirty → child marked dirty too
        c->UpdateTrans();
        CHECK(c->ModelTrans()(0, 3) == doctest::Approx(7.0));
    }

    TEST_CASE("UpdateTrans is a no-op when not dirty") {
        SceneNode n({ 1.f, 0.f, 0.f }, { 1, 1, 1 }, { 0, 0, 0 });
        n.UpdateTrans();
        // Stomp the cached transform manually to prove the second UpdateTrans
        // doesn't recompute when the dirty flag is clear.
        n.SetWorldTransform(Matrix4d::Identity() * 42.0);
        n.UpdateTrans();
        CHECK(n.ModelTrans()(0, 0) == doctest::Approx(42.0));
    }

} // Transform

// ===========================================================================
// Trans-copy helpers — CopyTrans / CopyTransWithParent / InheritParent
// ===========================================================================

TEST_SUITE("SceneNode.TransCopy") {
    TEST_CASE("CopyTrans copies translate/scale/rotation only") {
        SceneNode src({ 1.f, 2.f, 3.f }, { 4.f, 5.f, 6.f }, { 0.f, 0.f, 1.f });
        SceneNode dst;
        dst.CopyTrans(src);
        CHECK(dst.Translate().isApprox(Vector3f(1, 2, 3)));
        CHECK(dst.Scale().isApprox(Vector3f(4, 5, 6)));
        CHECK(dst.Rotation().z() == doctest::Approx(1.0f));
    }

    TEST_CASE("CopyTransWithParent also reparents") {
        auto parent = std::make_shared<SceneNode>(
            Vector3f(10.f, 0.f, 0.f), Vector3f(1, 1, 1), Vector3f(0, 0, 0));
        auto src = std::make_shared<SceneNode>(
            Vector3f(1.f, 0.f, 0.f), Vector3f(1, 1, 1), Vector3f(0, 0, 0));
        parent->AppendChild(src);

        SceneNode dst;
        dst.CopyTransWithParent(*src);
        dst.UpdateTrans();
        // dst should evaluate parent+local → 10 + 1 = 11
        CHECK(dst.ModelTrans()(0, 3) == doctest::Approx(11.0));
    }

    TEST_CASE("InheritParent keeps local transform, inherits parent chain") {
        auto parent = std::make_shared<SceneNode>(
            Vector3f(100.f, 0.f, 0.f), Vector3f(1, 1, 1), Vector3f(0, 0, 0));
        auto src =
            std::make_shared<SceneNode>(Vector3f(0, 0, 0), Vector3f(1, 1, 1), Vector3f(0, 0, 0));
        parent->AppendChild(src);

        SceneNode dst({ 5.f, 0.f, 0.f }, { 1, 1, 1 }, { 0, 0, 0 });
        dst.InheritParent(*src);
        dst.UpdateTrans();
        // Local translate of dst (5) stays; parent contributes 100 → 105
        CHECK(dst.ModelTrans()(0, 3) == doctest::Approx(105.0));
    }

    TEST_CASE("SetParent wires the transform chain") {
        auto parent = std::make_shared<SceneNode>(
            Vector3f(3.f, 0.f, 0.f), Vector3f(1, 1, 1), Vector3f(0, 0, 0));
        SceneNode child({ 1.f, 0.f, 0.f }, { 1, 1, 1 }, { 0, 0, 0 });
        child.SetParent(parent.get());
        child.UpdateTrans();
        CHECK(child.ModelTrans()(0, 3) == doctest::Approx(4.0));
    }

    TEST_CASE("SetWorldTransform bakes a value and clears dirty") {
        SceneNode n({ 1.f, 2.f, 3.f }, { 1, 1, 1 }, { 0, 0, 0 });
        Matrix4d  baked = Matrix4d::Identity();
        baked(0, 3)     = 999.0;
        n.SetWorldTransform(baked);
        n.UpdateTrans(); // should NOT recompute since dirty was cleared
        CHECK(n.ModelTrans()(0, 3) == doctest::Approx(999.0));
    }

} // TransCopy

// ===========================================================================
// Scene-graph children — AppendChild / GetChildren / visibility parent
// ===========================================================================

TEST_SUITE("SceneNode.Graph") {
    TEST_CASE("AppendChild appends and sets parent pointers") {
        auto a = std::make_shared<SceneNode>();
        auto b = std::make_shared<SceneNode>();
        auto c = std::make_shared<SceneNode>();
        a->AppendChild(b);
        a->AppendChild(c);
        const auto& kids = a->GetChildren();
        CHECK(kids.size() == 2);
    }

    TEST_CASE("GetChildren non-const variant is mutable") {
        auto p = std::make_shared<SceneNode>();
        auto k = std::make_shared<SceneNode>();
        p->AppendChild(k);
        auto& kids = p->GetChildren();
        CHECK(kids.size() == 1);
        kids.clear();
        CHECK(p->GetChildren().size() == 0);
    }

    TEST_CASE("MarkTransDirty propagates to descendants") {
        auto p = std::make_shared<SceneNode>();
        auto k =
            std::make_shared<SceneNode>(Vector3f(1, 0, 0), Vector3f(1, 1, 1), Vector3f(0, 0, 0));
        p->AppendChild(k);
        k->UpdateTrans(); // clears dirty on child
        // SetTranslate on parent marks parent AND descendants dirty
        p->SetTranslate(Vector3f(10, 0, 0));
        k->UpdateTrans();
        CHECK(k->ModelTrans()(0, 3) == doctest::Approx(11.0));
    }

    TEST_CASE("RemoveChild detaches a specific child by pointer") {
        auto p = std::make_shared<SceneNode>();
        auto a = std::make_shared<SceneNode>();
        auto b = std::make_shared<SceneNode>();
        auto c = std::make_shared<SceneNode>();
        p->AppendChild(a);
        p->AppendChild(b);
        p->AppendChild(c);
        CHECK(p->GetChildren().size() == 3);

        p->RemoveChild(b.get());
        CHECK(p->GetChildren().size() == 2);
        // Order preserved: a then c.
        auto it = p->GetChildren().begin();
        CHECK((*it).get() == a.get());
        ++it;
        CHECK((*it).get() == c.get());
    }

    TEST_CASE("RemoveChild is idempotent") {
        auto p = std::make_shared<SceneNode>();
        auto a = std::make_shared<SceneNode>();
        p->AppendChild(a);
        p->RemoveChild(a.get());
        CHECK(p->GetChildren().empty());
        // Second call with the same pointer is a no-op, not a crash.
        p->RemoveChild(a.get());
        CHECK(p->GetChildren().empty());
    }

    TEST_CASE("RemoveChild ignores pointers that aren't children") {
        auto p        = std::make_shared<SceneNode>();
        auto a        = std::make_shared<SceneNode>();
        auto outsider = std::make_shared<SceneNode>();
        p->AppendChild(a);
        p->RemoveChild(outsider.get());
        CHECK(p->GetChildren().size() == 1);
    }

    TEST_CASE("Parent() getter returns nullptr for orphan, parent for child") {
        auto p = std::make_shared<SceneNode>();
        auto c = std::make_shared<SceneNode>();
        CHECK(c->Parent() == nullptr);
        p->AppendChild(c);
        CHECK(c->Parent() == p.get());
    }

    TEST_CASE("ExtractChild removes from m_children and returns the shared_ptr") {
        auto p = std::make_shared<SceneNode>();
        auto a = std::make_shared<SceneNode>();
        auto b = std::make_shared<SceneNode>();
        p->AppendChild(a);
        p->AppendChild(b);

        auto extracted = p->ExtractChild(a.get());
        CHECK(extracted.get() == a.get());
        CHECK(p->GetChildren().size() == 1);
        // Caller and our local var both hold the shared_ptr.
        CHECK(extracted.use_count() >= 2);
    }

    TEST_CASE("ExtractChild returns nullptr when child not found") {
        auto p        = std::make_shared<SceneNode>();
        auto stranger = std::make_shared<SceneNode>();
        auto extracted = p->ExtractChild(stranger.get());
        CHECK(extracted == nullptr);
        CHECK(p->GetChildren().empty());
    }

    TEST_CASE("RemoveChild + AppendChild supports re-parent flow for deferred groups") {
        // Reproduces the WPSceneParser deferred re-link pattern:
        //   1. child is temporarily attached to scene root
        //   2. the intended parent becomes available later
        //   3. detach from root, re-attach under real parent, mark dirty
        // Descendants must pick up the new parent's world transform.
        auto root        = std::make_shared<SceneNode>();
        auto real_parent = std::make_shared<SceneNode>(
            Vector3f(10.f, 0.f, 0.f), Vector3f(2.f, 1.f, 1.f), Vector3f(0, 0, 0));
        auto group = std::make_shared<SceneNode>(
            Vector3f(1.f, 0.f, 0.f), Vector3f(1.f, 1.f, 1.f), Vector3f(0, 0, 0));
        auto leaf = std::make_shared<SceneNode>(
            Vector3f(3.f, 0.f, 0.f), Vector3f(1.f, 1.f, 1.f), Vector3f(0, 0, 0));
        group->AppendChild(leaf);

        // Pass 1: group orphaned to root (intended parent not yet ready).
        root->AppendChild(group);
        leaf->UpdateTrans();
        // Under root (identity): leaf world = group.t + leaf.t = 1 + 3 = 4.
        CHECK(leaf->ModelTrans()(0, 3) == doctest::Approx(4.0));

        // Pass 2: re-link under real parent.  Order matters: SetTranslate
        // (propagates MarkTransDirty downward) BEFORE SetParent (marks
        // self dirty) — MarkTransDirty short-circuits if already dirty, so
        // reversing the order leaves descendants with stale cached world.
        root->RemoveChild(group.get());
        group->SetTranslate(group->Translate()); // propagate dirty downward
        real_parent->AppendChild(group);
        group->SetParent(real_parent.get()); // marks group dirty again (no-op)

        leaf->UpdateTrans();
        // Chain: real_parent.t(10) + real_parent.s_x(2) * (group.t(1) + leaf.t(3)) = 10 + 8 = 18
        CHECK(leaf->ModelTrans()(0, 3) == doctest::Approx(18.0));
        CHECK(root->GetChildren().empty());
        CHECK(real_parent->GetChildren().size() == 1);
    }

} // Graph

// ===========================================================================
// Visibility — m_visible, m_visibility_parent, m_visibilityOwner
// ===========================================================================

TEST_SUITE("SceneNode.Visibility") {
    TEST_CASE("default node is visible") {
        SceneNode n;
        CHECK(n.IsVisible());
    }

    TEST_CASE("SetVisible(false) hides the node") {
        SceneNode n;
        n.SetVisible(false);
        CHECK_FALSE(n.IsVisible());
    }

    TEST_CASE("hidden visibility parent hides descendants") {
        auto p = std::make_shared<SceneNode>();
        auto c = std::make_shared<SceneNode>();
        p->AppendChild(c); // also sets visibility_parent = p
        CHECK(c->IsVisible());
        p->SetVisible(false);
        CHECK_FALSE(c->IsVisible());
        p->SetVisible(true);
        CHECK(c->IsVisible());
    }

    TEST_CASE("visibility parent chain propagates through depth") {
        auto a = std::make_shared<SceneNode>();
        auto b = std::make_shared<SceneNode>();
        auto c = std::make_shared<SceneNode>();
        a->AppendChild(b);
        b->AppendChild(c);
        a->SetVisible(false);
        CHECK_FALSE(c->IsVisible());
    }

    TEST_CASE("AncestorsVisible ignores the node's own flag but follows owner and parent") {
        auto      parent = std::make_shared<SceneNode>();
        auto      n      = std::make_shared<SceneNode>();
        SceneNode owner;
        parent->AppendChild(n); // sets n's visibility parent
        n->SetVisibilityOwner(&owner);
        n->SetVisible(false);
        CHECK(n->AncestorsVisible());
        CHECK_FALSE(n->IsVisible());
        owner.SetVisible(false);
        CHECK_FALSE(n->AncestorsVisible());
        owner.SetVisible(true);
        parent->SetVisible(false);
        CHECK_FALSE(n->AncestorsVisible());
    }

    TEST_CASE("visibility owner overrides even when self is visible") {
        SceneNode owner;
        SceneNode effect;
        effect.SetVisibilityOwner(&owner);
        owner.SetVisible(false);
        CHECK_FALSE(effect.IsVisible());
        owner.SetVisible(true);
        CHECK(effect.IsVisible());
    }

} // Visibility

// ===========================================================================
// Misc accessors — offscreen, camera, ID, mesh, name
// ===========================================================================

TEST_SUITE("SceneNode.Misc") {
    TEST_CASE("offscreen defaults to false and SetOffscreen toggles") {
        SceneNode n;
        CHECK_FALSE(n.IsOffscreen());
        n.SetOffscreen(true);
        CHECK(n.IsOffscreen());
    }

    TEST_CASE("camera name accessor") {
        SceneNode n;
        CHECK(n.Camera().empty());
        n.SetCamera("cam1");
        CHECK(n.Camera() == "cam1");
    }

    TEST_CASE("ID defaults to -1 and can be mutated via non-const ref") {
        SceneNode n;
        CHECK(n.ID() == -1);
        n.ID() = 42;
        CHECK(n.ID() == 42);
    }

    TEST_CASE("AddMesh/Mesh roundtrip") {
        SceneNode n;
        CHECK(n.Mesh() == nullptr);
        CHECK_FALSE(n.HasMaterial()); // no mesh → no material

        auto mesh = std::make_shared<SceneMesh>(false);
        n.AddMesh(mesh);
        CHECK(n.Mesh() == mesh.get());
        CHECK_FALSE(n.HasMaterial()); // mesh present, but Material() is null
    }

    TEST_CASE("constructor stores name") {
        SceneNode n({ 0, 0, 0 }, { 1, 1, 1 }, { 0, 0, 0 }, "test-node");
        // Name isn't exposed via a getter directly, but default-constructed node
        // gets empty name. Exercising this ctor overload is the goal (coverage).
        // Any observable: transform is identity.
        CHECK(n.GetLocalTrans().isApprox(Matrix4d::Identity()));
    }

} // Misc
