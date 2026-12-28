#include "SceneNode.h"

#include <Eigen/Geometry>

using namespace wallpaper;
using namespace Eigen;

Matrix4d wallpaper::LocalTransform(const Vector3d& origin, const Vector3d& scale,
                                   const Vector3d& angles) {
    Affine3d trans = Affine3d::Identity();
    trans.prescale(scale);

    trans.prerotate(AngleAxis<double>(angles.x(), Vector3d::UnitX())); // x
    trans.prerotate(AngleAxis<double>(angles.y(), Vector3d::UnitY())); // y
    trans.prerotate(AngleAxis<double>(angles.z(), Vector3d::UnitZ())); // z

    trans.pretranslate(origin);

    return trans.matrix();
}

Matrix4d SceneNode::GetLocalTrans() const {
    return LocalTransform(
        m_translate.cast<double>(), m_scale.cast<double>(), m_rotation.cast<double>());
}

void SceneNode::UpdateTrans() {
    if (! m_dirty) return;
    m_dirty = false;
    ++m_trans_epoch; // recomputed -> the world matrix may have changed

    if (m_parent) {
        m_parent->UpdateTrans();
    }
    {
        Affine3d trans = Affine3d::Identity();
        if (m_parent) {
            trans *= m_parent->ModelTrans();
        }
        m_trans = (trans * GetLocalTrans()).matrix();
    }
}

void SceneNode::MarkTransDirty() {
    if (! m_dirty) {
        m_dirty = true;
        for (auto& child : m_children) {
            child->MarkTransDirty();
        }
    }
}
