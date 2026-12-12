#pragma once
#include <iterator>
#include <unordered_map>
#include <utility>
#include <vector>

#include <Eigen/Dense>

#include "Core/Literals.hpp"

namespace wallpaper
{

// Accumulate an object's world transform from the authored parent chain.
//
// `authored_local` maps an object id to its declared parent and its own local
// transform. Walking the authored chain rather than the live scene graph
// matters because a node feeding an effect chain has its world node reset to
// identity, so the live chain no longer carries the transform its children
// need.
//
// `link_offset(parent_id, child_id)` returns the factor that sits between a
// parent's world and its child's local: the parent puppet's bone-attachment
// offset when the child rigs into a named attachment, identity otherwise.
// It is called once per parent-child link, never for the root.
//
// An id absent from the map contributes identity, and the depth bound keeps a
// malformed scene with a parent cycle from hanging the parser.
template<typename LinkOffset>
inline Eigen::Matrix4d WorldFromAuthoredChain(
    i32 id, const std::unordered_map<i32, std::pair<i32, Eigen::Matrix4d>>& authored_local,
    LinkOffset&& link_offset) {
    constexpr int max_depth = 64;

    std::vector<i32> chain;
    i32              c = id;
    for (int depth = 0; depth < max_depth && c >= 0; ++depth) {
        chain.push_back(c);
        auto it = authored_local.find(c);
        if (it == authored_local.end()) break;
        c = it->second.first;
    }

    Eigen::Matrix4d w = Eigen::Matrix4d::Identity();
    for (auto rit = chain.rbegin(); rit != chain.rend(); ++rit) {
        auto lit = authored_local.find(*rit);
        if (lit == authored_local.end()) continue;
        if (rit != chain.rbegin()) w = w * link_offset(*std::prev(rit), *rit);
        w = w * lit->second.second;
    }
    return w;
}

// The same walk with no attachment offsets: every link is parent * local.
inline Eigen::Matrix4d WorldFromAuthoredChain(
    i32 id, const std::unordered_map<i32, std::pair<i32, Eigen::Matrix4d>>& authored_local) {
    return WorldFromAuthoredChain(id, authored_local, [](i32, i32) {
        return Eigen::Matrix4d::Identity().eval();
    });
}

} // namespace wallpaper
