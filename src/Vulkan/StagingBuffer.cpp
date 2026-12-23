#include "StagingBuffer.hpp"
#include <algorithm>
#include <cstring>
#include "Util.hpp"
#include "Device.hpp"
#include "StagingBufferDetail.hpp"

using namespace wallpaper::vulkan;

#define CHECK_REF(ref, act)                                                  \
    if (! ref) {                                                             \
        LOG_ERROR("stage ref not available, index %d", ref.m_virtual_index); \
        {                                                                    \
            act;                                                             \
        }                                                                    \
    }

StagingBuffer::StagingBuffer(const Device& d, VkDeviceSize size, VkBufferUsageFlags usage,
                             size_t slot_count)
    : m_device(d),
      m_size_step(size),
      m_usage(usage),
      m_slot_count(slot_count == 0 ? 1 : slot_count),
      m_stage_raws(slot_count == 0 ? 1 : slot_count, nullptr),
      m_stage_bufs(slot_count == 0 ? 1 : slot_count) {}
// destroy() is idempotent. Running it here releases the virtual blocks when an
// owner is dropped without an explicit destroy() (a failed init skips it).
StagingBuffer::~StagingBuffer() { destroy(); }

void StagingBuffer::setCurrentSlot(size_t slot) {
    if (slot < m_slot_count) m_current_slot = slot;
}

namespace
{
std::optional<VmaBufferParameters> CreateGpuBuffer(VmaAllocator allocator, VkBufferUsageFlags usage,
                                                   std::size_t size) {
    do {
        VmaBufferParameters buffer;
        VkBufferCreateInfo  ci {
             .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
             .pNext = nullptr,
             .size  = size,
             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | usage,
        };
        buffer.req_size                  = ci.size;
        VmaAllocationCreateInfo vma_info = {};
        vma_info.usage                   = VMA_MEMORY_USAGE_GPU_ONLY;
        VVK_CHECK_ACT(break, vvk::CreateBuffer(allocator, ci, vma_info, buffer.handle));
        return buffer;
    } while (false);
    return std::nullopt;
}

void RecordCopyBuffer(const BufferParameters& dst_buf, const BufferParameters& src_buf,
                      vvk::CommandBuffer& cmd) {
    VkBufferCopy copy {
        .srcOffset = 0,
        .dstOffset = 0,
        .size      = src_buf.req_size,
    };
    cmd.CopyBuffer(src_buf.handle, dst_buf.handle, copy);

    VkBufferMemoryBarrier in_bar {
        .sType         = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .pNext         = nullptr,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT,
        .buffer        = dst_buf.handle,
        .offset        = 0,
        .size          = VK_WHOLE_SIZE,
    };
    cmd.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                        VK_DEPENDENCY_BY_REGION_BIT,
                        in_bar);
}
} // namespace

StagingBuffer::VirtualBlock* StagingBuffer::newVirtualBlock(VkDeviceSize nsize) {
    auto it = std::find_if(m_virtual_blocks.begin(), m_virtual_blocks.end(), [nsize](auto& b) {
        return ! b.enabled && b.size >= nsize;
    });
    if (it == std::end(m_virtual_blocks)) {
        VkDeviceSize offset = m_virtual_blocks.empty()
                                  ? 0
                                  : m_virtual_blocks.back().offset + m_virtual_blocks.back().size;

        m_virtual_blocks.push_back({});
        it                    = m_virtual_blocks.end() - 1;
        VkDeviceSize min_size = nsize > m_size_step ? nsize : m_size_step;
        // Exponential growth: new block at least as large as all existing blocks combined.
        // This amortizes staging buffer resizes (each resize copies the full buffer).
        it->size   = std::max(min_size, offset);
        it->index  = (size_t)std::distance(m_virtual_blocks.begin(), it);
        it->offset = offset;
    }
    auto& block = *it;

    VmaVirtualBlockCreateInfo blockCreateInfo = {};
    blockCreateInfo.size                      = block.size;

    VVK_CHECK_ACT(return nullptr, vmaCreateVirtualBlock(&blockCreateInfo, &block.handle));
    block.enabled = true;

    LOG_INFO("new buffer block(%p), size: %d, index: %d / %d",
             this,
             block.size,
             block.index,
             m_virtual_blocks.size());
    return &block;
}
bool StagingBuffer::increaseBuf(VkDeviceSize nsize) {
    // Grow all per-slot staging buffers in lockstep.  Map the NEW buffer
    // before unmapping the OLD, so memcpy goes directly host-to-host
    // without a full-size temp std::vector<uint8_t>.  Peak transient host
    // RAM drops from (old_size + newsize + tmp == old_size + 2*newsize)
    // to (old_size + newsize), saving up to newsize bytes per slot
    // (~16-32 MiB on a heavy scene grow).
    //
    // The two CPU_ONLY allocations have independent VmaAllocation handles;
    // VMA permits concurrent persistent maps on different allocations (the
    // per-VkDeviceMemory map-twice prohibition is per-allocation, and each
    // VmaAllocation sub-region maps independently).  The m_stage_bufs[s]
    // member only holds one buffer at a time (the old until move-assign),
    // so the "VmaBufferParameters owns one Vulkan buffer" invariant is
    // preserved.  vvk::Handle::operator=(Handle&&) calls Release() on the
    // prior handle before takeover (see vvk/handle.hpp:25-31), so the old
    // VkBuffer is destroyed as part of the move into m_stage_bufs[s].
    //
    // The GPU buffer is shared; dropping m_gpu_buf.handle forces
    // recordUpload to recreate it at the new size before the next copy.
    auto old_size = m_stage_bufs[0].req_size;
    auto newsize  = old_size + nsize;

    for (size_t s = 0; s < m_slot_count; ++s) {
        // An unmappable slot is an expected failure after an earlier allocate()
        // failed, so report it rather than tripping the check macro's assert.
        if (m_stage_raws[s] == nullptr && mapStageBuf(s) != VK_SUCCESS) return false;

        // (1) Create the NEW buffer in a local; do not yet touch m_stage_bufs[s].
        VmaBufferParameters new_buf;
        if (! CreateStagingBuffer(m_device.vma_allocator(), newsize, new_buf)) return false;

        // (2) Map the NEW buffer; old buffer's map at m_stage_raws[s] is still live.
        void* new_raw = nullptr;
        VVK_CHECK_BOOL_RE(new_buf.handle.MapMemory(&new_raw));

        // (3) Direct host-to-host copy: old map → new map, old_size bytes.
        detail::copyStagingPayload(static_cast<const uint8_t*>(m_stage_raws[s]),
                                   old_size,
                                   static_cast<uint8_t*>(new_raw),
                                   newsize);

        // (4) Tear down the OLD buffer: unmap, then move-assign the new
        // buffer into the slot (vvk::Handle's move-assign Release()s the
        // prior handle, so the old VkBuffer is destroyed here).
        m_stage_bufs[s].handle.UnMapMemory();
        m_stage_bufs[s] = std::move(new_buf);

        // (5) Record the new map raw pointer.
        m_stage_raws[s] = new_raw;
    }

    m_gpu_buf.handle = nullptr;
    LOG_INFO("increase buffer size: %d (all %zu slots)", nsize, m_slot_count);
    return true;
}

bool StagingBuffer::allocate() {
    for (size_t s = 0; s < m_slot_count; ++s) {
        if (! CreateStagingBuffer(m_device.vma_allocator(), m_size_step, m_stage_bufs[s]))
            return false;
        VVK_CHECK_BOOL_RE(m_stage_bufs[s].handle.MapMemory(&m_stage_raws[s]));
    }
    auto* block = newVirtualBlock(m_size_step);
    return block != nullptr;
}

void StagingBuffer::destroy() {
    for (size_t s = 0; s < m_slot_count; ++s) {
        if (m_stage_raws[s] != nullptr) {
            m_stage_bufs[s].handle.UnMapMemory();
            m_stage_raws[s] = nullptr;
        }
        m_stage_bufs[s] = {};
    }
    for (auto& block : m_virtual_blocks) {
        if (block.enabled) {
            vmaClearVirtualBlock(block.handle);
            vmaDestroyVirtualBlock(block.handle);
        }
    }
    m_virtual_blocks.clear();

    m_gpu_buf = {};
}

bool StagingBuffer::allocateSubRef(VkDeviceSize size, StagingBufferRef& ref,
                                   VkDeviceSize alignment) {
    VkResult                       result;
    VmaVirtualAllocationCreateInfo allocCreateInfo = {};
    allocCreateInfo.size                           = size;
    allocCreateInfo.alignment                      = alignment;

    VmaVirtualAllocation allocation;
    VkDeviceSize         offset;

    auto setRef = [&offset, &allocation, size](StagingBufferRef& ref, VirtualBlock& block) {
        ref.size   = size;
        ref.offset = offset + block.offset;

        ref.m_allocation    = allocation;
        ref.m_virtual_index = block.index;
    };

    for (auto& block : m_virtual_blocks) {
        if (block.enabled && block.size >= size) {
            if (auto res = vmaVirtualAllocate(block.handle, &allocCreateInfo, &allocation, &offset);
                res == VK_SUCCESS) {
                setRef(ref, block);
                return true;
            }
        }
    }

    auto  old_block_num = m_virtual_blocks.size();
    auto* p_block       = newVirtualBlock(size);
    if (p_block == nullptr) return false;

    auto& block = *p_block;
    if (old_block_num < m_virtual_blocks.size()) {
        if (! increaseBuf(block.size)) {
            auto& block = m_virtual_blocks.back();
            vmaClearVirtualBlock(block.handle);
            vmaDestroyVirtualBlock(block.handle);
            m_virtual_blocks.pop_back();
            LOG_ERROR("increase buf failed, pop_back block, current: %d", m_virtual_blocks.size());
            return false;
        }
    }
    VVK_CHECK_BOOL_RE(vmaVirtualAllocate(block.handle, &allocCreateInfo, &allocation, &offset));
    setRef(ref, block);
    return true;
}
void StagingBuffer::unallocateSubRef(const StagingBufferRef& ref) {
    CHECK_REF(ref, ;);
    if (ref.m_virtual_index < m_virtual_blocks.size()) {
        auto& block = m_virtual_blocks[ref.m_virtual_index];
        vmaVirtualFree(block.handle, ref.m_allocation);
        if (block.enabled && vmaIsVirtualBlockEmpty(block.handle)) {
            vmaDestroyVirtualBlock(block.handle);
            block.handle  = VK_NULL_HANDLE;
            block.enabled = false;
        }
    } else {
        LOG_ERROR("unallocate stagingbuffer failed: wrong index %d", ref.m_virtual_index);
    }
}

VkResult StagingBuffer::mapStageBuf(size_t slot) {
    if (! detail::stageSlotMappable(m_stage_bufs[slot].handle.Allocation())) {
        LOG_ERROR("staging slot %zu has no buffer to map", slot);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return m_stage_bufs[slot].handle.MapMemory(&m_stage_raws[slot]);
}

bool StagingBuffer::writeSlotRange(const StagingBufferRef& ref, std::span<uint8_t> data,
                                   size_t offset, size_t first, size_t last) {
    VkDeviceSize size = std::min(ref.size - offset, data.size());
    for (size_t s = first; s < last; ++s) {
        if (m_stage_raws[s] == nullptr && mapStageBuf(s) != VK_SUCCESS) return false;
        uint8_t* raw = (uint8_t*)m_stage_raws[s];
        std::copy(data.begin(), data.begin() + size, raw + ref.offset + offset);
    }
    return true;
}

bool StagingBuffer::writeToBuf(const StagingBufferRef& ref, std::span<uint8_t> data,
                               size_t offset) {
    CHECK_REF(ref, return false);
    auto range = detail::stagingWriteSlotRange(m_slot_count, m_current_slot, m_broadcast);
    return writeSlotRange(ref, data, offset, range.first, range.last);
}

bool StagingBuffer::writeToBufAllSlots(const StagingBufferRef& ref, std::span<uint8_t> data,
                                       size_t offset) {
    CHECK_REF(ref, return false);
    auto range = detail::stagingWriteSlotRange(m_slot_count, m_current_slot, /*broadcast=*/true);
    return writeSlotRange(ref, data, offset, range.first, range.last);
}

bool StagingBuffer::fillBuf(const StagingBufferRef& ref, size_t offset, size_t size, uint8_t c) {
    CHECK_REF(ref, return false);
    // Broadcast: fill is only called during init (prepare) and the value
    // must be visible no matter which slot is later selected.
    VkDeviceSize size_ = std::min(ref.size - offset, size);
    for (size_t s = 0; s < m_slot_count; ++s) {
        if (m_stage_raws[s] == nullptr && mapStageBuf(s) != VK_SUCCESS) return false;
        uint8_t* raw       = (uint8_t*)m_stage_raws[s];
        uint8_t* raw_begin = raw + ref.offset + offset;
        std::fill(raw_begin, raw_begin + size_, c);
    }
    return true;
}

bool StagingBuffer::recordUpload(vvk::CommandBuffer& cmd) {
    auto& stage = m_stage_bufs[m_current_slot];
    if (! m_gpu_buf.handle) {
        if (auto opt = CreateGpuBuffer(m_device.vma_allocator(), m_usage, stage.req_size);
            opt.has_value()) {
            m_gpu_buf = std::move(opt.value());
        } else
            return false;
    }
    if (m_stage_raws[m_current_slot] != nullptr) {
        stage.handle.UnMapMemory();
        m_stage_raws[m_current_slot] = nullptr;
    }
    VVK_CHECK_BOOL_RE(
        vmaFlushAllocation(m_device.vma_allocator(), stage.handle.Allocation(), 0, VK_WHOLE_SIZE));
    RecordCopyBuffer(m_gpu_buf, stage, cmd);
    return true;
}

VkBuffer StagingBuffer::gpuBuf() const { return *m_gpu_buf.handle; }
