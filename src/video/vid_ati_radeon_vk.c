/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          ATI Radeon R100 (Radeon 7200) -- native Vulkan 3D & Hardware TCL
 *          backend (runtime-loaded vulkan-1.dll / libvulkan, zero link dep).
 */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <86box/86box.h>
#include <86box/device.h>
#include <86box/mem.h>
#include <86box/plat.h>
#include <86box/thread.h>
#include <86box/timer.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include <86box/vid_ati_radeon.h>
#include <86box/cpu_profile.h>
#include <86box/perf_capture.h>

uint64_t radeon_vk_live_rt_2mb_mask  = 0u;
uint64_t radeon_vk_dirty_rt_2mb_mask = 0u;

#ifdef RADEON_HAVE_VULKAN

#    define VK_NO_PROTOTYPES
#    include <vulkan/vulkan.h>
#    ifdef _WIN32
#        include <windows.h>
#    else
#        include <dlfcn.h>
#        include <time.h>
#    endif
#    include <86box/vid_ati_radeon_spv.h>
#    include <86box/vid_ati_radeon_r200_spv.h>
#    if defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
#        if defined(__GNUC__) || defined(__clang__)
#            include <immintrin.h>
#            define RVK_HAVE_AVX2_DISPATCH 1
#        else
#            include <emmintrin.h>
#        endif
#        define RVK_HAVE_SSE2 1
#    endif

#    ifdef RVK_HAVE_AVX2_DISPATCH
static int rvk_has_avx2 = -1;

static __attribute__((target("avx2"), noinline)) void
rvk_copy_wc_avx2(void *dst, const void *src, size_t bytes)
{
    uint8_t       *d = (uint8_t *) dst;
    const uint8_t *s = (const uint8_t *) src;
    while (bytes >= 256u) {
        if (bytes >= 512u)
            _mm_prefetch((const char *) (s + 256), _MM_HINT_T0);
        __m256i v0 = _mm256_loadu_si256((const __m256i *) (s + 0));
        __m256i v1 = _mm256_loadu_si256((const __m256i *) (s + 32));
        __m256i v2 = _mm256_loadu_si256((const __m256i *) (s + 64));
        __m256i v3 = _mm256_loadu_si256((const __m256i *) (s + 96));
        __m256i v4 = _mm256_loadu_si256((const __m256i *) (s + 128));
        __m256i v5 = _mm256_loadu_si256((const __m256i *) (s + 160));
        __m256i v6 = _mm256_loadu_si256((const __m256i *) (s + 192));
        __m256i v7 = _mm256_loadu_si256((const __m256i *) (s + 224));
        _mm256_storeu_si256((__m256i *) (d + 0), v0);
        _mm256_storeu_si256((__m256i *) (d + 32), v1);
        _mm256_storeu_si256((__m256i *) (d + 64), v2);
        _mm256_storeu_si256((__m256i *) (d + 96), v3);
        _mm256_storeu_si256((__m256i *) (d + 128), v4);
        _mm256_storeu_si256((__m256i *) (d + 160), v5);
        _mm256_storeu_si256((__m256i *) (d + 192), v6);
        _mm256_storeu_si256((__m256i *) (d + 224), v7);
        s += 256;
        d += 256;
        bytes -= 256u;
    }
    while (bytes >= 64u) {
        __m256i v0 = _mm256_loadu_si256((const __m256i *) (s + 0));
        __m256i v1 = _mm256_loadu_si256((const __m256i *) (s + 32));
        _mm256_storeu_si256((__m256i *) (d + 0), v0);
        _mm256_storeu_si256((__m256i *) (d + 32), v1);
        s += 64;
        d += 64;
        bytes -= 64u;
    }
    while (bytes >= 16u) {
        _mm_storeu_si128((__m128i *) d, _mm_loadu_si128((const __m128i *) s));
        s += 16;
        d += 16;
        bytes -= 16u;
    }
    if (bytes > 0u)
        memcpy(d, s, bytes);
}
#    endif

static inline void
rvk_copy_wc(void *dst, const void *src, size_t bytes)
{
#    ifdef RVK_HAVE_AVX2_DISPATCH
    if (rvk_has_avx2 < 0)
        rvk_has_avx2 = __builtin_cpu_supports("avx2") ? 1 : 0;
    if (rvk_has_avx2 > 0 && bytes >= 64u) {
        rvk_copy_wc_avx2(dst, src, bytes);
        return;
    }
#    endif
#    ifdef RVK_HAVE_SSE2
    uint8_t       *d = (uint8_t *) dst;
    const uint8_t *s = (const uint8_t *) src;
    while (bytes >= 128u) {
        if (bytes >= 384u)
            _mm_prefetch((const char *) (s + 256), _MM_HINT_T0);
        __m128i v0 = _mm_loadu_si128((const __m128i *) (s + 0));
        __m128i v1 = _mm_loadu_si128((const __m128i *) (s + 16));
        __m128i v2 = _mm_loadu_si128((const __m128i *) (s + 32));
        __m128i v3 = _mm_loadu_si128((const __m128i *) (s + 48));
        __m128i v4 = _mm_loadu_si128((const __m128i *) (s + 64));
        __m128i v5 = _mm_loadu_si128((const __m128i *) (s + 80));
        __m128i v6 = _mm_loadu_si128((const __m128i *) (s + 96));
        __m128i v7 = _mm_loadu_si128((const __m128i *) (s + 112));
        _mm_storeu_si128((__m128i *) (d + 0), v0);
        _mm_storeu_si128((__m128i *) (d + 16), v1);
        _mm_storeu_si128((__m128i *) (d + 32), v2);
        _mm_storeu_si128((__m128i *) (d + 48), v3);
        _mm_storeu_si128((__m128i *) (d + 64), v4);
        _mm_storeu_si128((__m128i *) (d + 80), v5);
        _mm_storeu_si128((__m128i *) (d + 96), v6);
        _mm_storeu_si128((__m128i *) (d + 112), v7);
        s += 128;
        d += 128;
        bytes -= 128u;
    }
    while (bytes >= 64u) {
        __m128i v0 = _mm_loadu_si128((const __m128i *) (s + 0));
        __m128i v1 = _mm_loadu_si128((const __m128i *) (s + 16));
        __m128i v2 = _mm_loadu_si128((const __m128i *) (s + 32));
        __m128i v3 = _mm_loadu_si128((const __m128i *) (s + 48));
        _mm_storeu_si128((__m128i *) (d + 0), v0);
        _mm_storeu_si128((__m128i *) (d + 16), v1);
        _mm_storeu_si128((__m128i *) (d + 32), v2);
        _mm_storeu_si128((__m128i *) (d + 48), v3);
        s += 64;
        d += 64;
        bytes -= 64u;
    }
    while (bytes >= 16u) {
        _mm_storeu_si128((__m128i *) d, _mm_loadu_si128((const __m128i *) s));
        s += 16;
        d += 16;
        bytes -= 16u;
    }
    if (bytes > 0u)
        memcpy(d, s, bytes);
#    else
    memcpy(dst, src, bytes);
#    endif
}

/* Sizing constants for persistently-mapped streaming buffers */
#    define RVK_VB_SIZE           (16u * 1024u * 1024u)
#    define RVK_R200_VB_SIZE      (32u * 1024u * 1024u)
#    define RVK_VB_DEF_BYTES      128u /* First 128 B hold static binding-1 defaults for vtx32 */
#    define RVK_IB_SIZE           (4u * 1024u * 1024u)
#    define RVK_UBO_SIZE          (16u * 1024u * 1024u)
#    define RVK_R200_UBO_SIZE     (32u * 1024u * 1024u)
#    define RVK_TEX_STAGING_SIZE  (32u * 1024u * 1024u)
#    define RVK_MAX_DRAWS         4096u
#    define RVK_MAX_TEX_UPLOADS   256u
#    define RVK_MAX_TEX_CACHE     1024u
#    define RVK_TEX_HASH_SIZE     4096u
#    define RVK_MAX_SAMPLERS      64u
#    define RVK_MAX_PIPELINES     256u
#    define RVK_PIPE_HASH_SIZE    512u
#    define RVK_MAX_DESC_SETS     16384u
#    define RVK_DSET_HASH_SIZE    8192u
#    define RVK_MAX_RT_W          2048u
#    define RVK_MAX_RT_H          2048u
#    define RVK_MAX_RT_SLOTS      128u
#    define RVK_MAX_GPU_CUBES     4u
#    define RVK_DRAW_BUFS         16u
#    define RVK_JOB_RING_SIZE     32u

typedef struct rvk_dset_slot_t {
    VkDescriptorSet dset;
    VkImageView     views[6];
    VkSampler       samplers[6];
    VkImageView     cube_views[6];
    VkSampler       cube_samplers[6];
} rvk_dset_slot_t;

typedef struct rvk_rt_slot_t {
    uint32_t       w;
    uint32_t       h;
    VkImage        color_img;
    VkDeviceMemory color_mem;
    VkImageView    color_view;
    VkImageView    color_view_abgr;
    VkImage        depth_img;
    VkDeviceMemory depth_mem;
    VkImageView    depth_view;
    VkFramebuffer  fb;
    int            gpu_color_valid;
    int            vram_dirty;
    uint32_t       gpu_color_off;
    uint32_t       gpu_color_pitch;
    uint32_t       gpu_color_fmt;
    int            gpu_depth_valid;
    int            depth_layout_ready;
    uint32_t       gpu_depth_off;
    uint32_t       gpu_depth_pitch;
    uint32_t       gpu_depth_fmt;
    int            pending_fc;
    uint32_t       pending_fc_val;
    uint32_t       pending_fc_pitch;
    int            pending_fc_bpp;
    uint64_t       render_gen;
    uint64_t       last_used;
} rvk_rt_slot_t;

typedef struct rvk_gpu_cube_t {
    int            used;
    uint32_t       w;
    uint32_t       h;
    uint32_t       fmt;
    VkImage        img;
    VkDeviceMemory mem;
    VkImageView    view;
    uint32_t       face_mc[6];
    uint64_t       face_gen[6];
    uint64_t       face_bgen[6];
    int            face_inited[6];
    uint64_t       last_used;
} rvk_gpu_cube_t;

/* Must match std140 layout of RadeonUBO in vid_ati_radeon_vs.glsl / fs.glsl */
typedef struct rvk_ubo_t {
    float    rt_size[4];
    float    vport_scale[4];
    float    vport_offset[4];
    uint32_t flags[4];
    uint32_t pp_regs[4];
    uint32_t tcl_ctl[4];
    uint32_t tcl_light_ctl[4];
    uint32_t tcl_light_ctl2[4];
    uint32_t txcblend[4];
    uint32_t txablend[4];
    uint32_t txformat[4];
    float    tfactor[3][4];
    float    tex_dims[3][4];
    float    mat_emissive[4];
    float    mat_ambient[4];
    float    mat_diffuse[4];
    float    mat_specular[4];
    float    tcl_vec[128][4];
    float    tcl_scl[64];
    float    fog_params[4]; /* x=w_scale (0x1dbc), y=w_offset (0x1dc0), z=0, w=0 */
    uint32_t fog_table[64]; /* 256 x uint8_t fog table entries packed LE */
} rvk_ubo_t;

/* Must match std140 layout of R200UBO in vid_ati_radeon_r200_vs.glsl / fs.glsl */
typedef struct rvk_r200_ubo_t {
    float    rt_size[4];
    float    vport_scale[4];
    float    vport_offset[4];
    uint32_t vap_vte[4];
    uint32_t vtx_fmt[4];
    uint32_t pp_regs[4];
    uint32_t pp_regs2[4];
    uint32_t mat_sel0[4];
    uint32_t mat_sel1[4];
    uint32_t per_light[4];
    uint32_t tex_proc[4];
    uint32_t in_vtx_addr[4];
    uint32_t txformat[8];
    uint32_t txformat_x[8];
    uint32_t txmulti_ctl[8];
    uint32_t txfilter[8];
    float    tex_dims[6][4];
    float    tfactor[8][4];
    uint32_t stage[16][4];
    uint32_t tcl_vec[R200_VS_VEC_COUNT][4];
    float    tcl_scl[R200_SS_SCL_COUNT];
    float    fog_params[4]; /* x=w_scale (0x1dbc), y=w_offset (0x1dc0), z=0, w=0 */
    uint32_t fog_table[64]; /* 256 x uint8_t fog table entries packed LE */
} rvk_r200_ubo_t;

typedef struct rvk_pipe_key_t {
    uint32_t topology;
    uint32_t cull_mode;
    uint32_t front_face;
    uint32_t z_enable;
    uint32_t z_write;
    uint32_t z_func;
    uint32_t stencil_enable;
    uint32_t stencil_func;
    uint32_t stencil_fail;
    uint32_t stencil_zpass;
    uint32_t stencil_zfail;
    uint32_t blend_enable;
    uint32_t blend_op;
    uint32_t src_blend;
    uint32_t dst_blend;
    uint32_t sep_alpha;
    uint32_t blend_op_a;
    uint32_t src_blend_a;
    uint32_t dst_blend_a;
    uint32_t color_mask;
    uint32_t depth_bias;
    uint32_t compact_vtx;
} rvk_pipe_key_t;

typedef struct rvk_pipe_entry_t {
    rvk_pipe_key_t key;
    VkPipeline     pipe;
} rvk_pipe_entry_t;

typedef struct rvk_sampler_key_t {
    uint32_t mag_linear;
    uint32_t min_linear;
    uint32_t mip_linear;
    uint32_t has_mips;
    uint32_t wrap_s;
    uint32_t wrap_t;
    uint32_t max_aniso;
    uint32_t min_mip;
    int32_t  lod_bias_q;
} rvk_sampler_key_t;

typedef struct rvk_sampler_entry_t {
    rvk_sampler_key_t key;
    VkSampler         sampler;
} rvk_sampler_entry_t;

typedef struct rvk_tex_entry_t {
    int            used;
    int            is_cube;
    uint32_t       mc_addr;
    uint32_t       cubic_offset[5];
    uint32_t       fmt;
    uint32_t       w;
    uint32_t       h;
    uint32_t       pitch;
    uint32_t       num_mips;
    uint32_t       tile_mode;
    uint64_t       hash;
    uint64_t       verified_block_gen;
    uint32_t       verified_cp_gen;
    uint32_t       verified_tex_gen;
    uint32_t       span_sz;
    uint64_t       last_used;
    uint64_t       last_batch_id;
    VkFormat       vk_fmt;
    VkImage        image;
    VkDeviceMemory mem;
    VkImageView    view;
    uint64_t       alt_batch_id;
    VkImage        alt_image;
    VkDeviceMemory alt_mem;
    VkImageView    alt_view;
} rvk_tex_entry_t;

typedef struct rvk_tex_upload_t {
    VkImage  image;
    VkImage  src_img; /* Non-NULL: GPU-to-GPU vkCmdCopyImage from RT src_img layer 0 -> image array_layer */
    uint32_t w;
    uint32_t h;
    int32_t  src_x;
    int32_t  src_y;
    int32_t  dst_x;
    int32_t  dst_y;
    uint32_t mip_level;
    uint32_t array_layer;
    uint32_t staging_offset;
    uint8_t  preserve_dst;
} rvk_tex_upload_t;

typedef struct rvk_draw_cmd_t {
    VkPipeline  pipe;
    uint32_t    ubo_offset;
    VkImageView tex_view[6];
    VkSampler   tex_sampler[6];
    VkImageView cube_view[6];
    VkSampler   cube_sampler[6];
    VkRect2D    scissor;
    int32_t     vtx_off;
    uint32_t    ib_offset;
    uint32_t    num_verts;
    uint32_t    num_indices;
    float       bias_const;
    float       bias_slope;
    float       blend_const[4];
    uint32_t    stencil_ref;
    uint32_t    stencil_mask;
    uint32_t    stencil_wmask;
    uint8_t     use_vram_vb;
    uint8_t     vb_bind_off;
} rvk_draw_cmd_t;

typedef struct rvk_buf_t {
    VkBuffer       buf;
    VkDeviceMemory mem;
    void          *mapped;
    uint32_t       size;
} rvk_buf_t;

typedef struct rvk_pass_buf_t {
    rvk_draw_cmd_t   draws[RVK_MAX_DRAWS];
    rvk_tex_upload_t tex_uploads[RVK_MAX_TEX_UPLOADS];
    uint64_t         busy_seq;
} rvk_pass_buf_t;

typedef enum rvk_job_kind_t {
    RVK_JOB_PASS = 0,
    RVK_JOB_SUBMIT_ONLY,
    RVK_JOB_SYNC_SLOT,
    RVK_JOB_TEX_UPLOAD
} rvk_job_kind_t;

typedef struct rvk_job_t {
    rvk_job_kind_t           kind;
    uint32_t                 slot;
    int                      pass_buf_idx;
    uint32_t                 num_draws;
    uint32_t                 num_tex_uploads;
    uint32_t                 w;
    uint32_t                 h;
    VkImage                  color_img;
    VkImage                  depth_img;
    VkFramebuffer            fb;
    int                      use_fc_color;
    int                      need_color_upload;
    VkClearColorValue        clear_color;
    int                      use_fc_depth;
    int                      need_depth_upload;
    int                      clear_depth_init;
    VkImage                  depth_copy_src;
    VkClearDepthStencilValue clear_ds;
    int                      do_readback;
    int                      do_submit;
} rvk_job_t;

/* Function pointer table for dynamic Vulkan loading */
#    define RVK_GLOBAL_FUNCS(X) \
        X(vkCreateInstance)

#    define RVK_INST_FUNCS(X)                     \
        X(vkDestroyInstance)                      \
        X(vkEnumeratePhysicalDevices)             \
        X(vkGetPhysicalDeviceProperties)          \
        X(vkGetPhysicalDeviceFeatures)            \
        X(vkGetPhysicalDeviceMemoryProperties)    \
        X(vkGetPhysicalDeviceQueueFamilyProperties) \
        X(vkGetPhysicalDeviceFormatProperties)    \
        X(vkCreateDevice)                         \
        X(vkGetDeviceProcAddr)

#    define RVK_DEV_FUNCS(X)                \
        X(vkDestroyDevice)                  \
        X(vkGetDeviceQueue)                 \
        X(vkDeviceWaitIdle)                 \
        X(vkCreateCommandPool)              \
        X(vkDestroyCommandPool)             \
        X(vkResetCommandPool)               \
        X(vkAllocateCommandBuffers)         \
        X(vkBeginCommandBuffer)             \
        X(vkEndCommandBuffer)               \
        X(vkQueueSubmit)                    \
        X(vkCreateFence)                    \
        X(vkDestroyFence)                   \
        X(vkWaitForFences)                  \
        X(vkResetFences)                    \
        X(vkCreateBuffer)                   \
        X(vkDestroyBuffer)                  \
        X(vkGetBufferMemoryRequirements)    \
        X(vkAllocateMemory)                 \
        X(vkFreeMemory)                     \
        X(vkBindBufferMemory)               \
        X(vkMapMemory)                      \
        X(vkUnmapMemory)                    \
        X(vkCreateImage)                    \
        X(vkDestroyImage)                   \
        X(vkGetImageMemoryRequirements)     \
        X(vkBindImageMemory)                \
        X(vkCreateImageView)                \
        X(vkDestroyImageView)               \
        X(vkCreateSampler)                  \
        X(vkDestroySampler)                 \
        X(vkCreateShaderModule)             \
        X(vkDestroyShaderModule)            \
        X(vkCreateRenderPass)               \
        X(vkDestroyRenderPass)              \
        X(vkCreateFramebuffer)              \
        X(vkDestroyFramebuffer)             \
        X(vkCreateDescriptorSetLayout)      \
        X(vkDestroyDescriptorSetLayout)     \
        X(vkCreateDescriptorPool)           \
        X(vkDestroyDescriptorPool)          \
        X(vkResetDescriptorPool)            \
        X(vkAllocateDescriptorSets)         \
        X(vkUpdateDescriptorSets)           \
        X(vkCreatePipelineLayout)           \
        X(vkDestroyPipelineLayout)          \
        X(vkCreatePipelineCache)            \
        X(vkDestroyPipelineCache)           \
        X(vkGetPipelineCacheData)           \
        X(vkCreateGraphicsPipelines)        \
        X(vkDestroyPipeline)                \
        X(vkCmdPipelineBarrier)             \
        X(vkCmdClearColorImage)             \
        X(vkCmdClearDepthStencilImage)      \
        X(vkCmdCopyBufferToImage)           \
        X(vkCmdCopyImageToBuffer)           \
        X(vkCmdCopyImage)                   \
        X(vkCmdBeginRenderPass)             \
        X(vkCmdEndRenderPass)               \
        X(vkCmdBindPipeline)                \
        X(vkCmdBindDescriptorSets)          \
        X(vkCmdBindVertexBuffers)           \
        X(vkCmdBindIndexBuffer)             \
        X(vkCmdSetViewport)                 \
        X(vkCmdSetScissor)                  \
        X(vkCmdSetDepthBias)                \
        X(vkCmdSetBlendConstants)           \
        X(vkCmdSetStencilCompareMask)       \
        X(vkCmdSetStencilWriteMask)         \
        X(vkCmdSetStencilReference)         \
        X(vkCmdDraw)                        \
        X(vkCmdDrawIndexed)

typedef struct radeon_vk_t {
    int   ready;
    void *lib;

    PFN_vkGetInstanceProcAddr pfn_vkGetInstanceProcAddr;
#    define RVK_DECL(fn) PFN_##fn fn;
    RVK_GLOBAL_FUNCS(RVK_DECL)
    RVK_INST_FUNCS(RVK_DECL)
    RVK_DEV_FUNCS(RVK_DECL)
#    undef RVK_DECL

    VkInstance                       instance;
    VkPhysicalDevice                 phys_dev;
    VkPhysicalDeviceProperties       phys_props;
    VkPhysicalDeviceFeatures         phys_feats;
    VkPhysicalDeviceMemoryProperties mem_props;
    int                              bc_supported;
    int                              aniso_supported;
    int                              bgra_vtx_supported;
    uint32_t                         queue_family;
    radeon_t                        *dev;
    VkDevice                         device;
    VkQueue                          queue;
    VkCommandPool                    cmd_pools[2];
    VkCommandBuffer                  cmd_bufs[2];
    VkFence                          fences[2];
    uint32_t                         cur_slot;
    VkCommandPool                    cmd_pool;
    VkCommandBuffer                  cmd_buf;
    VkFence                          fence;
    int                              inflight;
    uint32_t                         inflight_slot;
    uint64_t                         inflight_batch_id;
    int                              inflight_has_rb;
    uint32_t                         inflight_rb_w;
    uint32_t                         inflight_rb_h;
    uint32_t                         inflight_rb_mc;
    uint32_t                         inflight_rb_pitch;
    uint32_t                         inflight_rb_fmt;
    uint64_t                         inflight_rb_gen;
    uint64_t                         dfb_render_gen[2];

    VkShaderModule        vs_mod;
    VkShaderModule        fs_mod;
    VkDescriptorSetLayout desc_layout;
    VkDescriptorPool      desc_pools[2];
    VkPipelineLayout      pipe_layout;
    VkPipelineCache       pipe_cache;
    int                   pipe_cache_dirty;
    char                  pipe_cache_path[1280];
    VkRenderPass          render_pass;
    VkFormat              depth_fmt;

    /* Current Render Target (active view into rt_slots[cur_rt_idx]) */
    rvk_rt_slot_t  rt_slots[RVK_MAX_RT_SLOTS];
    rvk_gpu_cube_t gpu_cubes[RVK_MAX_GPU_CUBES];
    uint64_t       rt_exact_bloom;
    uint64_t       rt_dirty_mask[2];
    uint64_t       rt_live_mask[2];
    uint32_t       rt_slots_hi;
    int            cur_rt_idx;
    uint64_t       rt_lru_tick;
    uint64_t       rt_render_gen_tick;
    uint32_t       pvs_scan_gen;
    uint32_t       pvs_scan_pvs1;
    int            pvs_scan_max_pidx;
    int            pvs_scan_has_rel;
    uint32_t       rt_w;
    uint32_t       rt_h;
    VkImage        color_img;
    VkDeviceMemory color_mem;
    VkImageView    color_view;
    VkImage        depth_img;
    VkDeviceMemory depth_mem;
    VkImageView    depth_view;
    VkFramebuffer  fb;
    int            gpu_color_valid;
    int            vram_dirty;
    uint32_t       gpu_color_off;
    uint32_t       gpu_color_pitch;
    uint32_t       gpu_color_fmt;
    int            gpu_depth_valid;
    int            depth_layout_ready;
    uint32_t       gpu_depth_off;
    uint32_t       gpu_depth_pitch;
    uint32_t       gpu_depth_fmt;

    /* Per-Z-buffer pending depth/stencil fast-clear table (survives intervening offscreen/cubemap passes) */
    struct {
        uint32_t zb_off;
        int      mode;
        uint32_t val;
        float    z;
        uint32_t stencil;
    } pending_zb[16];

    /* 1x1 White Dummy 2D & Cube Textures */
    VkImage        dummy_img;
    VkDeviceMemory dummy_mem;
    VkImageView    dummy_view;
    VkImage        dummy_cube_img;
    VkDeviceMemory dummy_cube_mem;
    VkImageView    dummy_cube_view;
    VkSampler      dummy_sampler;

    /* Streaming & Readback Buffers */
    rvk_buf_t vb;
    rvk_buf_t ib;
    rvk_buf_t ubo;
    rvk_buf_t tex_staging;
    rvk_buf_t rt_color_staging[2];
    rvk_buf_t rt_depth_staging;
    rvk_buf_t rt_stencil_staging;

    uint32_t ubo_stride;
    uint32_t vb_used;
    uint32_t vb_limit;
    uint32_t ib_used;
    uint32_t ib_limit;
    uint32_t ubo_used;
    uint32_t ubo_limit;
    uint32_t tex_staging_used;
    uint32_t tex_staging_limit;

    /* Batch State (draws & tex_uploads point into pass_bufs[cur_pass_buf]) */
    rvk_pass_buf_t   *pass_bufs;
    uint32_t          cur_pass_buf;
    rvk_draw_cmd_t   *draws;
    uint32_t          num_draws;
    rvk_tex_upload_t *tex_uploads;
    uint32_t          num_tex_uploads;
    int               batch_uses_depth;
    int               batch_writes_depth;
    uint32_t          batch_color_offset;
    uint32_t          batch_color_pitch;
    uint32_t          batch_color_fmt;
    uint32_t          batch_depth_offset;
    uint32_t          batch_depth_pitch;
    uint32_t          batch_depth_fmt;

    /* Caches */
    rvk_pipe_entry_t    pipes[RVK_MAX_PIPELINES];
    uint16_t            pipe_hash[RVK_PIPE_HASH_SIZE];
    uint32_t            num_pipes;
    int                 has_last_pipe;
    rvk_pipe_key_t      last_pipe_key;
    VkPipeline          last_pipe;
    int                 has_last_pipe_raw;
    uint32_t            last_pipe_prim;
    int                 last_pipe_compact;
    uint32_t            last_pipe_rb3d;
    uint32_t            last_pipe_zs;
    uint32_t            last_pipe_bl;
    uint32_t            last_pipe_ab;
    uint32_t            last_pipe_cb;
    uint32_t            last_pipe_pm;
    uint32_t            last_pipe_se;
    int                 last_tex_valid[6];
    uint32_t            last_tex_off[6];
    uint32_t            last_tex_fmt[6];
    uint32_t            last_tex_filt[6];
    uint32_t            last_tex_size[6];
    uint32_t            last_tex_pitch[6];
    uint32_t            last_tex_mc[6];
    uint32_t            last_tex_span[6];
    uint64_t            last_tex_bgen[6];
    VkImageView         last_tex_view[6];
    uint32_t            last_tex_w[6];
    uint32_t            last_tex_h[6];
    uint32_t            last_tex_mips[6];
    uint32_t            last_tex_gen[6];
    uint8_t             last_tex_is_vram[6];
    uint8_t             last_tex_is_cube[6];
    uint32_t            last_tex_cp_gen[6];
    uint32_t            last_tex_cubic_off[6][5];
    uint8_t             last_unit_samp_valid[6];
    uint32_t            last_unit_samp_filt[6];
    uint32_t            last_unit_samp_fmtx[6];
    uint32_t            last_unit_samp_mips[6];
    VkSampler           last_unit_samp[6];
    rvk_sampler_entry_t samplers[RVK_MAX_SAMPLERS];
    uint32_t            num_samplers;
    int                 has_last_sampler;
    rvk_sampler_key_t   last_sampler_key;
    VkSampler           last_sampler;
    int                 has_last_sampler_raw;
    uint32_t            last_samp_filt;
    uint32_t            last_samp_fmtx;
    uint32_t            last_samp_mips;
    int                 last_samp_r200;
    rvk_tex_entry_t     tex_cache[RVK_MAX_TEX_CACHE];
    struct {
        uint32_t mc_addr;
        int16_t  slot;
        uint16_t pad;
    } tex_hash[RVK_TEX_HASH_SIZE];
    uint64_t            tex_lru_tick;
    uint64_t            batch_id;
    uint64_t            total_flushes;

    /* Per-batch UBO deduplication cache */
    int      has_last_ubo;
    uint32_t last_ubo_gen;
    int      last_ubo_tcl_en;
    uint32_t last_ubo_rt_w;
    uint32_t last_ubo_rt_h;
    uint32_t last_ubo_tex_w[6];
    uint32_t last_ubo_tex_h[6];
    uint32_t last_ubo_tex_img_w[6];
    uint32_t last_ubo_tex_img_h[6];
    uint32_t last_ubo_off;
    int      has_tfactor_cache;
    uint32_t last_tfactor_raw[8];
    float    last_tfactor_f[8][4];

    /* Multi-pass command buffer state (per-slot descriptor pools & background worker) */
    int             cmd_recording;
    int             w_cmd_recording[2];
    int             dset_dirty[2];
    uint32_t        desc_sets_used[2];
    rvk_dset_slot_t dset_cache[2][RVK_DSET_HASH_SIZE];
    VkResult        last_submit_result[2];
    uint64_t        inflight_job_seq;

    /* Background Vulkan record + submit worker thread (cache-line isolated SPSC ring).
       Each cross-thread mutable line is separated by 128 bytes to avoid 64B cache-line
       false sharing and L2 adjacent-line prefetcher bouncing, regardless of calloc alignment. */
    thread_t *worker_thread;
    event_t  *worker_wake_ev;
    event_t  *worker_done_ev;
    int       worker_stop;

    uint8_t   pad_ring_prod[128];
    uint64_t  job_head;        /* producer-owned (CPU emulation thread) */
    uint64_t  job_tail_cached; /* producer-side shadow of job_tail */

    uint8_t   pad_ring_waiter[128];
    int       worker_waiter;   /* read-mostly on consumer; written only when CPU blocks */

    uint8_t   pad_ring_cons[128];
    uint64_t  job_tail;        /* consumer-owned (Vulkan worker thread) */
    uint64_t  job_head_cached; /* consumer-side shadow of job_head */

    uint8_t   pad_ring_sleep[128];
    int       worker_sleeping; /* read-mostly on producer; written only on sleep/wake */

    uint8_t   pad_ring_data[128];
    rvk_job_t job_ring[RVK_JOB_RING_SIZE];

    /* Persistent 1:1 GPU mirror of guest VRAM (lazily synced per 64 KB block via vram_block_gen):
       eliminates per-frame ReBAR re-uploads of static track/car vertex buffers! */
    rvk_buf_t       vram_buf;
    uint32_t        vram_synced_gen[RADEON_VRAM_MAX_BLOCKS];
    uint64_t        vram_block_used_batch[RADEON_VRAM_MAX_BLOCKS];
    uint32_t        perf_vb_hits;
    uint32_t        perf_vram_syncs;

    /* Per-second perf telemetry (RADEON_LOG=1) */
    uint32_t perf_vsyncs;
    uint32_t perf_flushes;
    uint32_t perf_submits;
    uint32_t perf_draws;
    uint32_t perf_tex_up;
    uint32_t perf_up_col;
    uint32_t perf_up_inv;
    uint32_t perf_up_drt;
    uint32_t perf_up_off;
    uint32_t perf_up_pf;
    uint32_t perf_fc_col;
    uint32_t perf_up_zb;
    uint32_t perf_fc_zb;
    uint64_t perf_vk_us;
    uint64_t perf_wvk_us;
    uint64_t perf_rb_us;
    uint64_t perf_tex_us;
    uint64_t perf_draw_us;
    uint64_t perf_rec_us;
    uint64_t perf_wrec_us;
    uint64_t perf_flush_nested_us;
    uint64_t perf_last_pflip_us;
    uint32_t perf_last_pflip_frame;
    uint32_t perf_pflip_dt_us[128];
    uint32_t perf_pflip_dt_cnt;
    uint32_t perf_pflip_max_vgap;
    uint32_t perf_pflip_hitches;
} radeon_vk_t;

static uint32_t rvk_lut_rgb565[65536];
static uint32_t rvk_lut_argb1555[65536];
static int      rvk_luts_ready = 0;

static void
rvk_init_luts(void)
{
    if (rvk_luts_ready)
        return;
    for (uint32_t p = 0; p < 65536u; p++) {
        uint32_t r5 = (p >> 11) & 31u;
        uint32_t g6 = (p >> 5) & 63u;
        uint32_t b5 = p & 31u;
        rvk_lut_rgb565[p] = 0xff000000u
            | (((r5 << 3) | (r5 >> 2)) << 16)
            | (((g6 << 2) | (g6 >> 4)) << 8)
            | ((b5 << 3) | (b5 >> 2));

        uint32_t a1  = (p & 0x8000u) ? 0xff000000u : 0u;
        uint32_t ar5 = (p >> 10) & 31u;
        uint32_t ag5 = (p >> 5) & 31u;
        uint32_t ab5 = p & 31u;
        rvk_lut_argb1555[p] = a1
            | (((ar5 << 3) | (ar5 >> 2)) << 16)
            | (((ag5 << 3) | (ag5 >> 2)) << 8)
            | ((ab5 << 3) | (ab5 >> 2));
    }
    rvk_luts_ready = 1;
}

static uint64_t
rvk_now_us(void)
{
#    ifdef _WIN32
    static LARGE_INTEGER freq = { { 0, 0 } };
    LARGE_INTEGER        now;
    if (freq.QuadPart == 0)
        QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (uint64_t) ((now.QuadPart * 1000000LL) / (freq.QuadPart ? freq.QuadPart : 1LL));
#    else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000ULL + (uint64_t) (ts.tv_nsec / 1000L);
#    endif
}

/* ------------------------------------------------------------------ */
/* Helpers.                                                            */
/* ------------------------------------------------------------------ */
static uint32_t
rvk_align_up(uint32_t val, uint32_t align)
{
    if (align <= 1u)
        return val;
    return (val + align - 1u) & ~(align - 1u);
}

static inline uint32_t
rvk_align_vb(uint32_t val, uint32_t stride)
{
    if (stride == 24u || stride == 48u)
        return ((val + 47u) / 48u) * 48u; /* lcm(16, 24/48) = 48: 16B SSE + 24B/48B stride aligned */
    if (stride == 36u)
        return ((val + 143u) / 144u) * 144u; /* lcm(16, 36) = 144: 16B SSE + 36B stride aligned */
    if (stride == 40u)
        return ((val + 79u) / 80u) * 80u; /* lcm(16, 40) = 80: 16B SSE + 40B stride aligned */
    return rvk_align_up(val, stride);
}

static uint32_t
rvk_find_mem_type(const radeon_vk_t *vk, uint32_t type_bits, VkMemoryPropertyFlags req)
{
    for (uint32_t i = 0; i < vk->mem_props.memoryTypeCount; i++) {
        if ((type_bits & (1u << i))
            && (vk->mem_props.memoryTypes[i].propertyFlags & req) == req)
            return i;
    }
    return UINT32_MAX;
}

static int
rvk_create_buf(radeon_vk_t *vk, uint32_t size, VkBufferUsageFlags usage,
               VkMemoryPropertyFlags pref_props, VkMemoryPropertyFlags req_props,
               rvk_buf_t *out, int *out_got_pref)
{
    memset(out, 0, sizeof(*out));
    out->size = size;
    if (out_got_pref)
        *out_got_pref = 0;

    VkBufferCreateInfo bci = { 0 };
    bci.sType              = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size               = size;
    bci.usage              = usage;
    bci.sharingMode        = VK_SHARING_MODE_EXCLUSIVE;

    if (vk->vkCreateBuffer(vk->device, &bci, NULL, &out->buf) != VK_SUCCESS)
        return 0;

    VkMemoryRequirements mr;
    vk->vkGetBufferMemoryRequirements(vk->device, out->buf, &mr);

    uint32_t mt = rvk_find_mem_type(vk, mr.memoryTypeBits, pref_props);
    if (mt != UINT32_MAX) {
        if (out_got_pref)
            *out_got_pref = 1;
    } else {
        mt = rvk_find_mem_type(vk, mr.memoryTypeBits, req_props);
    }
    if (mt == UINT32_MAX) {
        vk->vkDestroyBuffer(vk->device, out->buf, NULL);
        out->buf = VK_NULL_HANDLE;
        return 0;
    }

    VkMemoryAllocateInfo mai = { 0 };
    mai.sType                = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize       = mr.size;
    mai.memoryTypeIndex      = mt;

    if (vk->vkAllocateMemory(vk->device, &mai, NULL, &out->mem) != VK_SUCCESS) {
        vk->vkDestroyBuffer(vk->device, out->buf, NULL);
        out->buf = VK_NULL_HANDLE;
        return 0;
    }

    if (vk->vkBindBufferMemory(vk->device, out->buf, out->mem, 0) != VK_SUCCESS) {
        vk->vkFreeMemory(vk->device, out->mem, NULL);
        vk->vkDestroyBuffer(vk->device, out->buf, NULL);
        out->buf = VK_NULL_HANDLE;
        out->mem = VK_NULL_HANDLE;
        return 0;
    }

    if (req_props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        if (vk->vkMapMemory(vk->device, out->mem, 0, size, 0, &out->mapped) != VK_SUCCESS) {
            vk->vkFreeMemory(vk->device, out->mem, NULL);
            vk->vkDestroyBuffer(vk->device, out->buf, NULL);
            out->buf = VK_NULL_HANDLE;
            out->mem = VK_NULL_HANDLE;
            return 0;
        }
    }

    return 1;
}

static void
rvk_destroy_buf(radeon_vk_t *vk, rvk_buf_t *b)
{
    if (b->mapped && b->mem) {
        vk->vkUnmapMemory(vk->device, b->mem);
        b->mapped = NULL;
    }
    if (b->buf) {
        vk->vkDestroyBuffer(vk->device, b->buf, NULL);
        b->buf = VK_NULL_HANDLE;
    }
    if (b->mem) {
        vk->vkFreeMemory(vk->device, b->mem, NULL);
        b->mem = VK_NULL_HANDLE;
    }
}

static void
rvk_img_barrier(radeon_vk_t *vk, VkCommandBuffer cmd, VkImage img,
                VkImageAspectFlags aspect, uint32_t mip_count,
                VkImageLayout old_l, VkImageLayout new_l,
                VkAccessFlags src_acc, VkAccessFlags dst_acc,
                VkPipelineStageFlags src_stg, VkPipelineStageFlags dst_stg)
{
    VkImageMemoryBarrier bar           = { 0 };
    bar.sType                          = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    bar.oldLayout                      = old_l;
    bar.newLayout                      = new_l;
    bar.srcQueueFamilyIndex            = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex            = VK_QUEUE_FAMILY_IGNORED;
    bar.image                          = img;
    bar.subresourceRange.aspectMask    = aspect;
    bar.subresourceRange.baseMipLevel  = 0;
    bar.subresourceRange.levelCount    = mip_count;
    bar.subresourceRange.baseArrayLayer = 0;
    bar.subresourceRange.layerCount    = 1;
    bar.srcAccessMask                  = src_acc;
    bar.dstAccessMask                  = dst_acc;

    vk->vkCmdPipelineBarrier(cmd, src_stg, dst_stg, 0, 0, NULL, 0, NULL, 1, &bar);
}

static uint32_t rvk_color_cpp(uint32_t fmt);

static inline uint64_t
rvk_slot_2mb_mask(radeon_t *dev, const rvk_rt_slot_t *s)
{
    if (!dev || !s->gpu_color_off || !radeon_mc_is_vram(dev, s->gpu_color_off))
        return 0u;
    uint32_t v0   = radeon_mc_to_vram(dev, s->gpu_color_off);
    uint32_t ccpp = rvk_color_cpp(s->gpu_color_fmt);
    uint32_t span = (s->gpu_color_pitch >= s->w ? s->gpu_color_pitch : s->w) * ccpp * s->h;
    uint32_t v1   = (span > dev->vram_size - v0) ? dev->vram_size : (v0 + span);
    return radeon_vram_2mb_range_mask(v0, v1);
}

static void
rvk_rebuild_rt_dirty_2mb_mask(radeon_vk_t *vk)
{
    uint64_t dmask = 0u;
    for (int w = 0; w < 2; w++) {
        uint64_t m = vk->rt_dirty_mask[w];
        while (m) {
            uint32_t bit = (uint32_t) __builtin_ctzll(m);
            m &= m - 1u;
            const rvk_rt_slot_t *s = &vk->rt_slots[(uint32_t) (w * 64) + bit];
            if (s->gpu_color_valid && s->gpu_color_off && s->vram_dirty)
                dmask |= rvk_slot_2mb_mask(vk->dev, s);
            else
                vk->rt_dirty_mask[w] &= ~(1ull << bit);
        }
    }
    radeon_vk_dirty_rt_2mb_mask = dmask;
}

static inline void
rvk_mark_rt_dirty_bit(radeon_vk_t *vk, int idx, int dirty)
{
    if (idx < 0 || idx >= (int) RVK_MAX_RT_SLOTS)
        return;
    uint32_t w   = (uint32_t) idx >> 6;
    uint64_t b   = 1ull << ((uint32_t) idx & 63u);
    int      was = (vk->rt_dirty_mask[w] & b) != 0u;
    if (dirty) {
        vk->rt_dirty_mask[w] |= b;
        radeon_vk_dirty_rt_2mb_mask |= rvk_slot_2mb_mask(vk->dev, &vk->rt_slots[idx]);
    } else if (was) {
        vk->rt_dirty_mask[w] &= ~b;
        rvk_rebuild_rt_dirty_2mb_mask(vk);
    }
}

static void
rvk_rebuild_rt_bloom(radeon_vk_t *vk)
{
    uint64_t bloom = 0u;
    uint64_t lmask = 0u;
    for (int w = 0; w < 2; w++) {
        uint64_t m = vk->rt_live_mask[w];
        while (m) {
            uint32_t bit = (uint32_t) __builtin_ctzll(m);
            m &= m - 1u;
            const rvk_rt_slot_t *s = &vk->rt_slots[(uint32_t) (w * 64) + bit];
            if (s->gpu_color_valid && s->gpu_color_off && s->color_view != VK_NULL_HANDLE) {
                bloom |= (1ull << ((s->gpu_color_off >> 12) & 63u));
                lmask |= rvk_slot_2mb_mask(vk->dev, s);
            } else {
                vk->rt_live_mask[w] &= ~(1ull << bit);
            }
        }
    }
    vk->rt_exact_bloom         = bloom;
    radeon_vk_live_rt_2mb_mask = lmask;
}

static inline void
rvk_mark_rt_live_bit(radeon_vk_t *vk, int idx, int live)
{
    if (idx < 0 || idx >= (int) RVK_MAX_RT_SLOTS)
        return;
    uint32_t w   = (uint32_t) idx >> 6;
    uint64_t b   = 1ull << ((uint32_t) idx & 63u);
    int      was = (vk->rt_live_mask[w] & b) != 0u;
    if (live) {
        vk->rt_live_mask[w] |= b;
        vk->rt_exact_bloom |= (1ull << ((vk->rt_slots[idx].gpu_color_off >> 12) & 63u));
        radeon_vk_live_rt_2mb_mask |= rvk_slot_2mb_mask(vk->dev, &vk->rt_slots[idx]);
    } else if (was) {
        vk->rt_live_mask[w] &= ~b;
        rvk_rebuild_rt_bloom(vk);
    }
}

static void
rvk_save_cur_rt(radeon_vk_t *vk)
{
    if (vk->cur_rt_idx < 0 || vk->cur_rt_idx >= (int) RVK_MAX_RT_SLOTS)
        return;
    rvk_rt_slot_t *s         = &vk->rt_slots[vk->cur_rt_idx];
    uint32_t       old_off   = s->gpu_color_off;
    int            old_live  = s->gpu_color_valid && s->gpu_color_off && s->color_view != VK_NULL_HANDLE;
    int            old_dirty = s->gpu_color_valid && s->gpu_color_off && s->vram_dirty;
    s->w                     = vk->rt_w;
    s->h                     = vk->rt_h;
    s->color_img             = vk->color_img;
    s->color_mem             = vk->color_mem;
    s->color_view            = vk->color_view;
    s->depth_img             = vk->depth_img;
    s->depth_mem             = vk->depth_mem;
    s->depth_view            = vk->depth_view;
    s->fb                    = vk->fb;
    s->gpu_color_valid       = vk->gpu_color_valid;
    s->vram_dirty            = vk->vram_dirty;
    s->gpu_color_off         = vk->gpu_color_off;
    s->gpu_color_pitch       = vk->gpu_color_pitch;
    s->gpu_color_fmt         = vk->gpu_color_fmt;
    s->gpu_depth_valid       = vk->gpu_depth_valid;
    s->depth_layout_ready    = vk->depth_layout_ready;
    s->gpu_depth_off         = vk->gpu_depth_off;
    s->gpu_depth_pitch       = vk->gpu_depth_pitch;
    s->gpu_depth_fmt         = vk->gpu_depth_fmt;
    int new_dirty = s->gpu_color_valid && s->gpu_color_off && s->vram_dirty;
    if (new_dirty && old_dirty && old_off != s->gpu_color_off) {
        rvk_mark_rt_dirty_bit(vk, vk->cur_rt_idx, 1);
        rvk_rebuild_rt_dirty_2mb_mask(vk);
    } else {
        rvk_mark_rt_dirty_bit(vk, vk->cur_rt_idx, new_dirty);
    }
    int new_live = s->gpu_color_valid && s->gpu_color_off && s->color_view != VK_NULL_HANDLE;
    if (new_live && old_live && old_off != s->gpu_color_off) {
        rvk_mark_rt_live_bit(vk, vk->cur_rt_idx, 1);
        rvk_rebuild_rt_bloom(vk);
    } else {
        rvk_mark_rt_live_bit(vk, vk->cur_rt_idx, new_live);
    }
}

static void
rvk_load_cur_rt(radeon_vk_t *vk, int idx)
{
    rvk_rt_slot_t *s      = &vk->rt_slots[idx];
    vk->cur_rt_idx        = idx;
    s->last_used          = ++vk->rt_lru_tick;
    vk->rt_w              = s->w;
    vk->rt_h              = s->h;
    vk->color_img         = s->color_img;
    vk->color_mem         = s->color_mem;
    vk->color_view        = s->color_view;
    vk->depth_img         = s->depth_img;
    vk->depth_mem         = s->depth_mem;
    vk->depth_view        = s->depth_view;
    vk->fb                = s->fb;
    vk->gpu_color_valid   = s->gpu_color_valid;
    vk->vram_dirty        = s->vram_dirty;
    vk->gpu_color_off     = s->gpu_color_off;
    vk->gpu_color_pitch   = s->gpu_color_pitch;
    vk->gpu_color_fmt     = s->gpu_color_fmt;
    vk->gpu_depth_valid   = s->gpu_depth_valid;
    vk->depth_layout_ready = s->depth_layout_ready;
    vk->gpu_depth_off     = s->gpu_depth_off;
    vk->gpu_depth_pitch   = s->gpu_depth_pitch;
    vk->gpu_depth_fmt     = s->gpu_depth_fmt;
}

static void
rvk_destroy_gpu_cube(radeon_vk_t *vk, rvk_gpu_cube_t *c)
{
    if (c->view)
        vk->vkDestroyImageView(vk->device, c->view, NULL);
    if (c->img)
        vk->vkDestroyImage(vk->device, c->img, NULL);
    if (c->mem)
        vk->vkFreeMemory(vk->device, c->mem, NULL);
    memset(c, 0, sizeof(*c));
}

static void
rvk_destroy_rt_slot(radeon_vk_t *vk, rvk_rt_slot_t *s)
{
    if (s->fb)
        vk->vkDestroyFramebuffer(vk->device, s->fb, NULL);
    if (s->color_view_abgr)
        vk->vkDestroyImageView(vk->device, s->color_view_abgr, NULL);
    if (s->color_view)
        vk->vkDestroyImageView(vk->device, s->color_view, NULL);
    if (s->color_img)
        vk->vkDestroyImage(vk->device, s->color_img, NULL);
    if (s->color_mem)
        vk->vkFreeMemory(vk->device, s->color_mem, NULL);
    if (s->depth_view)
        vk->vkDestroyImageView(vk->device, s->depth_view, NULL);
    if (s->depth_img)
        vk->vkDestroyImage(vk->device, s->depth_img, NULL);
    if (s->depth_mem)
        vk->vkFreeMemory(vk->device, s->depth_mem, NULL);
    int idx = (int) (s - vk->rt_slots);
    memset(s, 0, sizeof(*s));
    rvk_mark_rt_dirty_bit(vk, idx, 0);
    rvk_mark_rt_live_bit(vk, idx, 0);
    memset(vk->dset_cache, 0, sizeof(vk->dset_cache));
    vk->dset_dirty[0] = 1;
    vk->dset_dirty[1] = 1;
    memset(vk->last_tex_valid, 0, sizeof(vk->last_tex_valid));
}

static void
rvk_destroy_rt(radeon_vk_t *vk)
{
    rvk_save_cur_rt(vk);
    for (uint32_t i = 0; i < RVK_MAX_RT_SLOTS; i++)
        rvk_destroy_rt_slot(vk, &vk->rt_slots[i]);
    vk->rt_exact_bloom          = 0u;
    vk->rt_dirty_mask[0]        = 0u;
    vk->rt_dirty_mask[1]        = 0u;
    vk->rt_live_mask[0]         = 0u;
    vk->rt_live_mask[1]         = 0u;
    radeon_vk_live_rt_2mb_mask  = 0u;
    radeon_vk_dirty_rt_2mb_mask = 0u;
    vk->rt_slots_hi             = 0u;
    vk->cur_rt_idx         = -1;
    vk->rt_w               = 0;
    vk->rt_h               = 0;
    vk->color_img          = VK_NULL_HANDLE;
    vk->color_mem          = VK_NULL_HANDLE;
    vk->color_view         = VK_NULL_HANDLE;
    vk->depth_img          = VK_NULL_HANDLE;
    vk->depth_mem          = VK_NULL_HANDLE;
    vk->depth_view         = VK_NULL_HANDLE;
    vk->fb                 = VK_NULL_HANDLE;
    vk->gpu_color_valid    = 0;
    vk->vram_dirty         = 0;
    vk->gpu_depth_valid    = 0;
    vk->depth_layout_ready = 0;
}

static void rvk_worker_wait_seq(radeon_vk_t *vk, uint64_t target_seq);
static void rvk_worker_wait_idle(radeon_vk_t *vk);
static void rvk_reset_ring_for_slot(radeon_vk_t *vk, uint32_t slot);
static void rvk_finish_inflight(radeon_t *dev);
static void rvk_sync_slot_vram_ex(radeon_t *dev, int slot_idx, int async);
static void rvk_sync_slot_vram(radeon_t *dev, int slot_idx);
static void rvk_submit_cmdbuf_ex(radeon_t *dev, int async, int has_rb,
                                 uint32_t rb_w, uint32_t rb_h, uint32_t rb_mc,
                                 uint32_t rb_pitch, uint32_t rb_fmt);
static uint32_t rvk_color_cpp(uint32_t fmt);
static void rvk_submit_cmdbuf(radeon_t *dev);
static void radeon_vk_flush_ex(radeon_t *dev, int need_vram_readback, int force_submit, int async);

static int
rvk_ensure_rt(radeon_t *dev, radeon_vk_t *vk, uint32_t w, uint32_t h, uint32_t color_off, uint32_t color_pitch)
{
    if (w < 1u)
        w = 1u;
    if (h < 1u)
        h = 1u;
    if (w > RVK_MAX_RT_W)
        w = RVK_MAX_RT_W;
    if (h > RVK_MAX_RT_H)
        h = RVK_MAX_RT_H;

    if (vk->fb != VK_NULL_HANDLE) {
        if (vk->gpu_color_valid && vk->gpu_color_off == color_off && vk->gpu_color_pitch == color_pitch
            && vk->rt_w >= w && vk->rt_h >= h)
            return 1;
        if (!vk->gpu_color_valid && vk->rt_w == w && vk->rt_h >= h && (vk->rt_h - h) <= 16u)
            return 1;
    }

    rvk_save_cur_rt(vk);

    /* Fast path 1: existing hot slot for the exact same VRAM RT (color_off + pitch)
       whose image dimensions already cover (w, h). A sub-viewport / scissored pass
       (e.g. pause UI with a shorter RE_WIDTH_HEIGHT) returning to a taller 2x FSAA
       backbuffer MUST reuse the hot slot instead of spawning a duplicate smaller slot
       that loses prior draws and forces VRAM color+depth uploads. */
    for (int i = 0; i < (int) RVK_MAX_RT_SLOTS; i++) {
        rvk_rt_slot_t *s = &vk->rt_slots[i];
        if (s->fb != VK_NULL_HANDLE && s->gpu_color_valid
            && s->gpu_color_off == color_off && s->gpu_color_pitch == color_pitch
            && s->w >= w && s->h >= h) {
            rvk_load_cur_rt(vk, i);
            return 1;
        }
    }

    /* If an older/smaller live slot aliases this same color_off (e.g. the RT grew
       after an earlier sub-viewport pass), sync it to VRAM and invalidate it so two
       slots never hold conflicting copies of the same VRAM render target. */
    for (int i = 0; i < (int) RVK_MAX_RT_SLOTS; i++) {
        rvk_rt_slot_t *s = &vk->rt_slots[i];
        if (s->fb != VK_NULL_HANDLE && s->gpu_color_valid && s->gpu_color_off == color_off) {
            if (s->vram_dirty)
                rvk_sync_slot_vram(dev, i);
            s->gpu_color_valid = 0;
            rvk_mark_rt_live_bit(vk, i, 0);
        }
    }

    /* Fast path 2: reuse a matching-dimension slot whose GPU contents are invalid/clean */
    int      reuse_same = -1;
    uint64_t reuse_lru  = UINT64_MAX;
    int      free_slot  = -1;
    for (int i = 0; i < (int) RVK_MAX_RT_SLOTS; i++) {
        rvk_rt_slot_t *s = &vk->rt_slots[i];
        if (s->fb == VK_NULL_HANDLE) {
            if (free_slot < 0)
                free_slot = i;
            continue;
        }
        if (s->w == w && s->h == h && !s->gpu_color_valid) {
            rvk_load_cur_rt(vk, i);
            return 1;
        }
        if (s->w == w && s->h == h && s->last_used < reuse_lru) {
            reuse_lru  = s->last_used;
            reuse_same = i;
        }
    }

    /* Prefer allocating a free slot or evicting an old LRU slot over clobbering a recently
       active double-buffer sibling of the same size. */
    if (free_slot < 0 && reuse_same >= 0 && vk->rt_lru_tick > reuse_lru + 8u) {
        rvk_load_cur_rt(vk, reuse_same);
        return 1;
    }

    /* Pick free slot or oldest LRU slot (prefer evicting small offscreen RTs
       before evicting a full-screen >=1024px backbuffer). */
    int slot = free_slot;
    if (slot < 0) {
        uint64_t best_lru = UINT64_MAX;
        if (w < 1024u) {
            for (int i = 0; i < (int) RVK_MAX_RT_SLOTS; i++) {
                if (vk->rt_slots[i].w < 1024u && vk->rt_slots[i].last_used < best_lru) {
                    best_lru = vk->rt_slots[i].last_used;
                    slot     = i;
                }
            }
        }
        if (slot < 0) {
            slot     = 0;
            best_lru = UINT64_MAX;
            for (int i = 0; i < (int) RVK_MAX_RT_SLOTS; i++) {
                if (vk->rt_slots[i].last_used < best_lru) {
                    best_lru = vk->rt_slots[i].last_used;
                    slot     = i;
                }
            }
        }
    }

    if (vk->rt_slots[slot].fb != VK_NULL_HANDLE) {
        if (vk->inflight)
            rvk_finish_inflight(dev);
        if (vk->cmd_recording)
            rvk_submit_cmdbuf(dev);
        if (vk->rt_slots[slot].vram_dirty)
            rvk_sync_slot_vram(dev, slot);
        rvk_worker_wait_idle(vk);
        vk->vkDeviceWaitIdle(vk->device);
        rvk_destroy_rt_slot(vk, &vk->rt_slots[slot]);
    }
    rvk_load_cur_rt(vk, slot);

    /* Color image (BGRA8) */
    VkImageCreateInfo ici = { 0 };
    ici.sType             = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType         = VK_IMAGE_TYPE_2D;
    ici.format            = VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent.width      = w;
    ici.extent.height     = h;
    ici.extent.depth      = 1;
    ici.mipLevels         = 1;
    ici.arrayLayers       = 1;
    ici.samples           = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling            = VK_IMAGE_TILING_OPTIMAL;
    ici.usage             = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
        | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.sharingMode       = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout     = VK_IMAGE_LAYOUT_UNDEFINED;

    if (vk->vkCreateImage(vk->device, &ici, NULL, &vk->color_img) != VK_SUCCESS)
        return 0;

    VkMemoryRequirements mr;
    vk->vkGetImageMemoryRequirements(vk->device, vk->color_img, &mr);
    uint32_t mt = rvk_find_mem_type(vk, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX)
        mt = rvk_find_mem_type(vk, mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo mai = { 0 };
    mai.sType                = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize       = mr.size;
    mai.memoryTypeIndex      = mt;
    if (vk->vkAllocateMemory(vk->device, &mai, NULL, &vk->color_mem) != VK_SUCCESS)
        return 0;
    vk->vkBindImageMemory(vk->device, vk->color_img, vk->color_mem, 0);

    VkImageViewCreateInfo ivci           = { 0 };
    ivci.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image                           = vk->color_img;
    ivci.viewType                        = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format                          = VK_FORMAT_B8G8R8A8_UNORM;
    ivci.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.baseMipLevel   = 0;
    ivci.subresourceRange.levelCount     = 1;
    ivci.subresourceRange.baseArrayLayer = 0;
    ivci.subresourceRange.layerCount     = 1;
    if (vk->vkCreateImageView(vk->device, &ivci, NULL, &vk->color_view) != VK_SUCCESS)
        return 0;

    /* Depth/Stencil image */
    ici.format = vk->depth_fmt;
    ici.usage  = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (vk->vkCreateImage(vk->device, &ici, NULL, &vk->depth_img) != VK_SUCCESS)
        return 0;

    vk->vkGetImageMemoryRequirements(vk->device, vk->depth_img, &mr);
    mt = rvk_find_mem_type(vk, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX)
        mt = rvk_find_mem_type(vk, mr.memoryTypeBits, 0);
    mai.allocationSize  = mr.size;
    mai.memoryTypeIndex = mt;
    if (vk->vkAllocateMemory(vk->device, &mai, NULL, &vk->depth_mem) != VK_SUCCESS)
        return 0;
    vk->vkBindImageMemory(vk->device, vk->depth_img, vk->depth_mem, 0);

    ivci.image                       = vk->depth_img;
    ivci.format                      = vk->depth_fmt;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (vk->vkCreateImageView(vk->device, &ivci, NULL, &vk->depth_view) != VK_SUCCESS)
        return 0;

    VkImageView atts[2]     = { vk->color_view, vk->depth_view };
    VkFramebufferCreateInfo fci = { 0 };
    fci.sType               = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fci.renderPass          = vk->render_pass;
    fci.attachmentCount     = 2;
    fci.pAttachments        = atts;
    fci.width               = w;
    fci.height              = h;
    fci.layers              = 1;
    if (vk->vkCreateFramebuffer(vk->device, &fci, NULL, &vk->fb) != VK_SUCCESS)
        return 0;

    vk->rt_w               = w;
    vk->rt_h               = h;
    vk->gpu_color_valid    = 0;
    vk->vram_dirty         = 0;
    vk->gpu_depth_valid    = 0;
    vk->depth_layout_ready = 0;
    if ((uint32_t) (vk->cur_rt_idx + 1) > vk->rt_slots_hi)
        vk->rt_slots_hi = (uint32_t) (vk->cur_rt_idx + 1);
    rvk_save_cur_rt(vk);
    radeon_log("RADEON VK: RT created %ux%u (slot %d)\n", w, h, vk->cur_rt_idx);
    return 1;
}

/* ------------------------------------------------------------------ */
/* R100 enum -> Vulkan enum mapping.                                   */
/* ------------------------------------------------------------------ */
static VkCompareOp
rvk_map_cmp(uint32_t op)
{
    switch (op & 7u) {
        case 0: return VK_COMPARE_OP_NEVER;
        case 1: return VK_COMPARE_OP_LESS;
        case 2: return VK_COMPARE_OP_LESS_OR_EQUAL;
        case 3: return VK_COMPARE_OP_EQUAL;
        case 4: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        case 5: return VK_COMPARE_OP_GREATER;
        case 6: return VK_COMPARE_OP_NOT_EQUAL;
        default: return VK_COMPARE_OP_ALWAYS;
    }
}

static VkStencilOp
rvk_map_stencil(uint32_t op)
{
    switch (op & 7u) {
        case 0: return VK_STENCIL_OP_KEEP;
        case 1: return VK_STENCIL_OP_ZERO;
        case 2: return VK_STENCIL_OP_REPLACE;
        case 3: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case 4: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case 5: return VK_STENCIL_OP_INVERT;
        default: return VK_STENCIL_OP_KEEP;
    }
}

static VkBlendOp
rvk_map_blend_op(uint32_t op)
{
    switch (op & 7u) {
        case 2:
        case 3:  return VK_BLEND_OP_SUBTRACT;
        case 4:  return VK_BLEND_OP_MIN;
        case 5:  return VK_BLEND_OP_MAX;
        case 6:
        case 7:  return VK_BLEND_OP_REVERSE_SUBTRACT;
        default: return VK_BLEND_OP_ADD;
    }
}

static VkBlendFactor
rvk_map_blend_factor(uint32_t f, int is_src)
{
    /* R100/R200 RB3D_BLENDCNTL accepts BOTH D3D blend codes (1..15) and OpenGL codes (32..46). */
    switch (f & 63u) {
        case 0:  return VK_BLEND_FACTOR_ZERO;
        case 1:  return VK_BLEND_FACTOR_ZERO;
        case 2:  return VK_BLEND_FACTOR_ONE;
        case 3:  return VK_BLEND_FACTOR_SRC_COLOR;
        case 4:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 5:  return VK_BLEND_FACTOR_SRC_ALPHA;
        case 6:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 7:  return VK_BLEND_FACTOR_DST_ALPHA;
        case 8:  return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 9:  return VK_BLEND_FACTOR_DST_COLOR;
        case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 14: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 15: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 32: return VK_BLEND_FACTOR_ZERO;
        case 33: return VK_BLEND_FACTOR_ONE;
        case 34: return VK_BLEND_FACTOR_SRC_COLOR;
        case 35: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 36: return VK_BLEND_FACTOR_DST_COLOR;
        case 37: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case 38: return VK_BLEND_FACTOR_SRC_ALPHA;
        case 39: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 40: return VK_BLEND_FACTOR_DST_ALPHA;
        case 41: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 42: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 43: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 44: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case 45: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case 46: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default: return is_src ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ZERO;
    }
}

static VkSamplerAddressMode
rvk_map_wrap(uint32_t mode)
{
    switch (mode & 7u) {
        case 0: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case 2:
        case 3:
        case 6:
        case 7: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case 4:
        case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

/* ------------------------------------------------------------------ */
/* Pipeline & Sampler Caches.                                          */
/* ------------------------------------------------------------------ */
static inline uint32_t
rvk_pipe_hash_key(const rvk_pipe_key_t *key)
{
    const uint32_t *p = (const uint32_t *) key;
    uint32_t        h = 2166136261u;
    for (uint32_t i = 0; i < (uint32_t) (sizeof(*key) / sizeof(uint32_t)); i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h ^ (h >> 16);
}

static VkPipeline
rvk_get_pipeline(radeon_vk_t *vk, const rvk_pipe_key_t *key)
{
    if (vk->has_last_pipe && memcmp(&vk->last_pipe_key, key, sizeof(*key)) == 0)
        return vk->last_pipe;

    const uint32_t hmask = RVK_PIPE_HASH_SIZE - 1u;
    uint32_t       h     = rvk_pipe_hash_key(key) & hmask;
    for (uint32_t probe = 0; probe < RVK_PIPE_HASH_SIZE; probe++) {
        uint16_t e = vk->pipe_hash[(h + probe) & hmask];
        if (e == 0u)
            break;
        uint32_t idx = (uint32_t) (e - 1u);
        if (memcmp(&vk->pipes[idx].key, key, sizeof(*key)) == 0) {
            vk->has_last_pipe = 1;
            vk->last_pipe_key = *key;
            vk->last_pipe     = vk->pipes[idx].pipe;
            return vk->pipes[idx].pipe;
        }
    }

    if (vk->num_pipes >= RVK_MAX_PIPELINES) {
        if (vk->inflight)
            rvk_finish_inflight(vk->dev);
        if (vk->cmd_recording)
            rvk_submit_cmdbuf(vk->dev);
        rvk_worker_wait_idle(vk);
        vk->vkDeviceWaitIdle(vk->device);
        for (uint32_t i = 0; i < vk->num_pipes; i++)
            vk->vkDestroyPipeline(vk->device, vk->pipes[i].pipe, NULL);
        vk->num_pipes         = 0;
        memset(vk->pipe_hash, 0, sizeof(vk->pipe_hash));
        vk->has_last_pipe     = 0;
        vk->has_last_pipe_raw = 0;
    }

    VkPipelineShaderStageCreateInfo stages[2];
    memset(stages, 0, sizeof(stages));
    stages[0].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vk->vs_mod;
    stages[0].pName  = "main";
    stages[1].sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = vk->fs_mod;
    stages[1].pName  = "main";

    VkVertexInputBindingDescription vbinds[2];
    memset(vbinds, 0, sizeof(vbinds));
    vbinds[0].binding   = 0;
    vbinds[0].inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    uint32_t num_vbinds = 1u;

    VkVertexInputAttributeDescription vattrs[16];
    uint32_t                          num_vattrs = 8u;
    if (key->compact_vtx == 6u) {
        vbinds[0].stride = sizeof(radeon_r200_vertex_t);
        num_vattrs       = 16u;
        for (uint32_t i = 0; i < 16u; i++) {
            vattrs[i].location = i;
            vattrs[i].binding  = 0;
            vattrs[i].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
            vattrs[i].offset   = i * 16u;
        }
    } else if (key->compact_vtx == 7u) {
        /* R200 compact 32-byte vertex: POS3f + RGBA8_UNORM + TC0_2f + TC1_2f; other attrs from binding 1 */
        vbinds[0].stride    = (uint32_t) sizeof(radeon_vk_vtx32_t);
        vbinds[1].binding   = 1;
        vbinds[1].stride    = 0;
        vbinds[1].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
        num_vbinds          = 2u;
        num_vattrs          = 16u;
        for (uint32_t i = 0; i < 16u; i++) {
            vattrs[i].location = i;
            vattrs[i].binding  = 1u;
            vattrs[i].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
            vattrs[i].offset   = 16u; /* (0, 0, 0, 1) default for COLOR1..3, TEX2..5, POS1 */
        }
        vattrs[0].binding  = 0u;
        vattrs[0].format   = VK_FORMAT_R32G32B32_SFLOAT;
        vattrs[0].offset   = (uint32_t) offsetof(radeon_vk_vtx32_t, pos);
        vattrs[1].offset   = 80u; /* R200 NORM0 = (0, 0, 1, 1) */
        vattrs[2].binding  = 0u;
        vattrs[2].format   = VK_FORMAT_R8G8B8A8_UNORM;
        vattrs[2].offset   = (uint32_t) offsetof(radeon_vk_vtx32_t, diffuse);
        vattrs[6].binding  = 0u;
        vattrs[6].format   = VK_FORMAT_R32G32_SFLOAT;
        vattrs[6].offset   = (uint32_t) offsetof(radeon_vk_vtx32_t, tc0);
        vattrs[7].binding  = 0u;
        vattrs[7].format   = VK_FORMAT_R32G32_SFLOAT;
        vattrs[7].offset   = (uint32_t) offsetof(radeon_vk_vtx32_t, tc1);
        vattrs[12].offset  = 48u; /* WEIGHTS = (1, 0, 0, 0) */
        vattrs[14].offset  = 48u; /* PTSZ/SHIN/PVMS = (1, 0, 0, 0) */
        vattrs[15].offset  = 64u; /* DISCRETE_FOG = (1, 0, 0, 1) */
    } else if (key->compact_vtx >= 8u && key->compact_vtx <= 16u) {
        /* R200 compact native vertex layouts (zero-copy eligible with vram_buf):
           - 8  (32B): D3D8 PVS attr0=POS3f, attr1=BGRA8, attr2=TC0_2f, attr3=TC1_2f
           - 9  (24B): D3D8 PVS attr0=POS3f, attr1=BGRA8, attr2=TC0_2f
           - 10 (16B): D3D8 PVS attr0=POS3f, attr1=BGRA8
           - 11 (40B): D3D8 PVS attr0=POS3f@0, [skip 4B], attr2=FLOAT3@16, attr3=BGRA8@28, attr4=TC0_2f@32
           - 12 (24B): FF TCL   attr0=POS3f@0, attr2=BGRA8@12, attr6=TC0_2f@16
           - 13 (40B): D3D8 PVS attr0=POS3f, attr1=BGRA8, attr2=TC0_2f, attr3=TC1_2f, attr4=TC2_2f
           - 14 (48B): D3D8 PVS attr0=POS3f, attr1=BGRA8, attr2=TC0_2f, attr3=TC1_2f, attr4=TC2_2f, attr5=TC3_2f
           - 15 (40B): D3D8 PVS attr0=POS3f@0, [skip 16B], attr3=BGRA8@28, attr4=TC0_2f@32
           - 16 (36B): D3D9 PVS attr0=POS3f@0, attr1=NORM3f@12, [skip 4B], attr2=TC0_2f@28 */
        VkFormat cfmt       = vk->bgra_vtx_supported ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
        vbinds[0].stride    = (key->compact_vtx == 10u) ? 16u
                            : ((key->compact_vtx == 9u || key->compact_vtx == 12u) ? 24u
                               : ((key->compact_vtx == 16u) ? 36u
                                  : ((key->compact_vtx == 11u || key->compact_vtx == 13u || key->compact_vtx == 15u) ? 40u
                                     : ((key->compact_vtx == 14u) ? 48u : (uint32_t) sizeof(radeon_vk_vtx32_t)))));
        vbinds[1].binding   = 1;
        vbinds[1].stride    = 0;
        vbinds[1].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
        num_vbinds          = 2u;
        num_vattrs          = 16u;
        for (uint32_t i = 0; i < 16u; i++) {
            vattrs[i].location = i;
            vattrs[i].binding  = 1u;
            vattrs[i].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
            vattrs[i].offset   = 16u; /* (0, 0, 0, 1) default */
        }
        vattrs[0].binding  = 0u;
        vattrs[0].format   = VK_FORMAT_R32G32B32_SFLOAT;
        vattrs[0].offset   = 0u;
        if (key->compact_vtx == 16u) {
            vattrs[1].binding = 0u;
            vattrs[1].format  = VK_FORMAT_R32G32B32_SFLOAT;
            vattrs[1].offset  = 12u;
            vattrs[2].binding = 0u;
            vattrs[2].format  = VK_FORMAT_R32G32_SFLOAT;
            vattrs[2].offset  = 28u;
        } else if (key->compact_vtx == 11u || key->compact_vtx == 15u) {
            vattrs[1].offset  = 80u; /* R200 NORM0 default = (0, 0, 1, 1) */
            if (key->compact_vtx == 11u) {
                vattrs[2].binding = 0u;
                vattrs[2].format  = VK_FORMAT_R32G32B32_SFLOAT;
                vattrs[2].offset  = 16u;
            }
            vattrs[3].binding = 0u;
            vattrs[3].format  = cfmt;
            vattrs[3].offset  = 28u;
            vattrs[4].binding = 0u;
            vattrs[4].format  = VK_FORMAT_R32G32_SFLOAT;
            vattrs[4].offset  = 32u;
        } else if (key->compact_vtx == 12u) {
            vattrs[1].offset  = 80u; /* R200 NORM0 default = (0, 0, 1, 1) */
            vattrs[2].binding = 0u;
            vattrs[2].format  = cfmt;
            vattrs[2].offset  = 12u;
            vattrs[6].binding = 0u;
            vattrs[6].format  = VK_FORMAT_R32G32_SFLOAT;
            vattrs[6].offset  = 16u;
        } else {
            vattrs[1].binding = 0u;
            vattrs[1].format  = cfmt;
            vattrs[1].offset  = 12u;
            if (key->compact_vtx != 10u) {
                vattrs[2].binding = 0u;
                vattrs[2].format  = VK_FORMAT_R32G32_SFLOAT;
                vattrs[2].offset  = 16u;
            }
            if (key->compact_vtx == 8u || key->compact_vtx == 13u || key->compact_vtx == 14u) {
                vattrs[3].binding = 0u;
                vattrs[3].format  = VK_FORMAT_R32G32_SFLOAT;
                vattrs[3].offset  = 24u;
            }
            if (key->compact_vtx == 13u || key->compact_vtx == 14u) {
                vattrs[4].binding = 0u;
                vattrs[4].format  = VK_FORMAT_R32G32_SFLOAT;
                vattrs[4].offset  = 32u;
            }
            if (key->compact_vtx == 14u) {
                vattrs[5].binding = 0u;
                vattrs[5].format  = VK_FORMAT_R32G32_SFLOAT;
                vattrs[5].offset  = 40u;
            }
        }
        vattrs[12].offset  = 48u;
        vattrs[14].offset  = 48u;
        vattrs[15].offset  = 64u;
    } else if (key->compact_vtx == 2u || key->compact_vtx == 3u || key->compact_vtx == 4u || key->compact_vtx == 5u) {
        int is_v24  = (key->compact_vtx == 3u);
        int is_v40  = (key->compact_vtx == 5u);
        int is_bgra = (key->compact_vtx >= 3u);

        vbinds[0].stride    = is_v24 ? 24u : (is_v40 ? 40u : (uint32_t) sizeof(radeon_vk_vtx32_t));
        vbinds[1].binding   = 1;
        vbinds[1].stride    = 0;
        vbinds[1].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
        num_vbinds          = 2u;

        vattrs[0].location = 0u;
        vattrs[0].binding  = 0u;
        vattrs[0].format   = VK_FORMAT_R32G32B32_SFLOAT;
        vattrs[0].offset   = (uint32_t) offsetof(radeon_vk_vtx32_t, pos);
        vattrs[1].location = 1u;
        vattrs[1].binding  = 1u;
        vattrs[1].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
        vattrs[1].offset   = 0u;  /* def_norm = (0, 0, 1, 0) */
        vattrs[2].location = 2u;
        vattrs[2].binding  = 0u;
        vattrs[2].format   = is_bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
        vattrs[2].offset   = (uint32_t) offsetof(radeon_vk_vtx32_t, diffuse);
        vattrs[3].location = 3u;
        vattrs[3].binding  = 1u;
        vattrs[3].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
        vattrs[3].offset   = 16u; /* def_spec = (0, 0, 0, 1) */
        vattrs[4].location = 4u;
        vattrs[4].binding  = 0u;
        vattrs[4].format   = VK_FORMAT_R32G32_SFLOAT;
        vattrs[4].offset   = (uint32_t) offsetof(radeon_vk_vtx32_t, tc0);
        vattrs[5].location = 5u;
        vattrs[5].binding  = is_v24 ? 1u : 0u;
        vattrs[5].format   = VK_FORMAT_R32G32_SFLOAT;
        vattrs[5].offset   = is_v24 ? 32u : (uint32_t) offsetof(radeon_vk_vtx32_t, tc1);
        vattrs[6].location = 6u;
        vattrs[6].binding  = is_v40 ? 0u : 1u;
        vattrs[6].format   = is_v40 ? VK_FORMAT_R32G32_SFLOAT : VK_FORMAT_R32G32B32A32_SFLOAT;
        vattrs[6].offset   = 32u; /* vtx40 tc2 @32, else def_tc2 = (0, 0, 1, 1) */
        vattrs[7].location = 7u;
        vattrs[7].binding  = 1u;
        vattrs[7].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
        vattrs[7].offset   = 48u; /* def_weights = (1, 0, 0, 0) */
    } else if (key->compact_vtx == 1u) {
        vbinds[0].stride   = sizeof(radeon_vk_vtx64_t);
        vattrs[0].location = 0u;
        vattrs[0].binding  = 0u;
        vattrs[0].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
        vattrs[0].offset   = (uint32_t) offsetof(radeon_vk_vtx64_t, pos);
        vattrs[1].location = 1u;
        vattrs[1].binding  = 0u;
        vattrs[1].format   = VK_FORMAT_R32G32B32_SFLOAT;
        vattrs[1].offset   = (uint32_t) offsetof(radeon_vk_vtx64_t, norm);
        vattrs[2].location = 2u;
        vattrs[2].binding  = 0u;
        vattrs[2].format   = VK_FORMAT_R8G8B8A8_UNORM;
        vattrs[2].offset   = (uint32_t) offsetof(radeon_vk_vtx64_t, diffuse);
        vattrs[3].location = 3u;
        vattrs[3].binding  = 0u;
        vattrs[3].format   = VK_FORMAT_R8G8B8A8_UNORM;
        vattrs[3].offset   = (uint32_t) offsetof(radeon_vk_vtx64_t, spec);
        vattrs[4].location = 4u;
        vattrs[4].binding  = 0u;
        vattrs[4].format   = VK_FORMAT_R32G32_SFLOAT;
        vattrs[4].offset   = (uint32_t) offsetof(radeon_vk_vtx64_t, tc0);
        vattrs[5].location = 5u;
        vattrs[5].binding  = 0u;
        vattrs[5].format   = VK_FORMAT_R32G32_SFLOAT;
        vattrs[5].offset   = (uint32_t) offsetof(radeon_vk_vtx64_t, tc1);
        vattrs[6].location = 6u;
        vattrs[6].binding  = 0u;
        vattrs[6].format   = VK_FORMAT_R32G32_SFLOAT;
        vattrs[6].offset   = (uint32_t) offsetof(radeon_vk_vtx64_t, tc2);
        vattrs[7].location = 7u;
        vattrs[7].binding  = 0u;
        vattrs[7].format   = VK_FORMAT_R8G8B8A8_UNORM;
        vattrs[7].offset   = (uint32_t) offsetof(radeon_vk_vtx64_t, weights);
    } else {
        vbinds[0].stride = sizeof(radeon_vk_vertex_t);
        for (uint32_t i = 0; i < 8u; i++) {
            vattrs[i].location = i;
            vattrs[i].binding  = 0;
            vattrs[i].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
            vattrs[i].offset   = i * 16u;
        }
    }

    VkPipelineVertexInputStateCreateInfo vi = { 0 };
    vi.sType                                = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount        = num_vbinds;
    vi.pVertexBindingDescriptions           = vbinds;
    vi.vertexAttributeDescriptionCount      = num_vattrs;
    vi.pVertexAttributeDescriptions         = vattrs;

    VkPipelineInputAssemblyStateCreateInfo ia = { 0 };
    ia.sType                                  = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology                               = (VkPrimitiveTopology) key->topology;
    ia.primitiveRestartEnable                 = VK_FALSE;

    VkPipelineViewportStateCreateInfo vp = { 0 };
    vp.sType                             = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount                     = 1;
    vp.scissorCount                      = 1;

    VkPipelineRasterizationStateCreateInfo rs = { 0 };
    rs.sType                                  = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.depthClampEnable                       = VK_FALSE;
    rs.rasterizerDiscardEnable                = VK_FALSE;
    rs.polygonMode                            = VK_POLYGON_MODE_FILL;
    rs.cullMode                               = (VkCullModeFlags) key->cull_mode;
    rs.frontFace                              = (VkFrontFace) key->front_face;
    rs.depthBiasEnable                        = key->depth_bias ? VK_TRUE : VK_FALSE;
    rs.lineWidth                              = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms = { 0 };
    ms.sType                                = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples                 = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo ds = { 0 };
    ds.sType                                 = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthTestEnable                       = key->z_enable ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable                      = (key->z_enable && key->z_write) ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp                        = rvk_map_cmp(key->z_func);
    ds.stencilTestEnable                     = key->stencil_enable ? VK_TRUE : VK_FALSE;
    ds.front.failOp                          = rvk_map_stencil(key->stencil_fail);
    ds.front.passOp                          = rvk_map_stencil(key->stencil_zpass);
    ds.front.depthFailOp                     = rvk_map_stencil(key->stencil_zfail);
    ds.front.compareOp                       = rvk_map_cmp(key->stencil_func);
    ds.back                                  = ds.front;

    VkPipelineColorBlendAttachmentState cba = { 0 };
    cba.blendEnable                         = key->blend_enable ? VK_TRUE : VK_FALSE;
    cba.srcColorBlendFactor                 = rvk_map_blend_factor(key->src_blend, 1);
    cba.dstColorBlendFactor                 = rvk_map_blend_factor(key->dst_blend, 0);
    cba.colorBlendOp                        = rvk_map_blend_op(key->blend_op);
    if (key->sep_alpha) {
        cba.srcAlphaBlendFactor = rvk_map_blend_factor(key->src_blend_a, 1);
        cba.dstAlphaBlendFactor = rvk_map_blend_factor(key->dst_blend_a, 0);
        cba.alphaBlendOp        = rvk_map_blend_op(key->blend_op_a);
    } else {
        cba.srcAlphaBlendFactor = cba.srcColorBlendFactor;
        cba.dstAlphaBlendFactor = cba.dstColorBlendFactor;
        cba.alphaBlendOp        = cba.colorBlendOp;
    }
    cba.colorWriteMask                      = (VkColorComponentFlags) key->color_mask;

    VkPipelineColorBlendStateCreateInfo cb = { 0 };
    cb.sType                               = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount                     = 1;
    cb.pAttachments                        = &cba;

    VkDynamicState dyn_states[7] = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS
    };
    VkPipelineDynamicStateCreateInfo dyn = { 0 };
    dyn.sType                            = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount                = 7;
    dyn.pDynamicStates                   = dyn_states;

    VkGraphicsPipelineCreateInfo pci = { 0 };
    pci.sType                        = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pci.stageCount                   = 2;
    pci.pStages                      = stages;
    pci.pVertexInputState            = &vi;
    pci.pInputAssemblyState          = &ia;
    pci.pViewportState               = &vp;
    pci.pRasterizationState          = &rs;
    pci.pMultisampleState            = &ms;
    pci.pDepthStencilState           = &ds;
    pci.pColorBlendState             = &cb;
    pci.pDynamicState                = &dyn;
    pci.layout                       = vk->pipe_layout;
    pci.renderPass                   = vk->render_pass;
    pci.subpass                      = 0;

    VkPipeline pipe = VK_NULL_HANDLE;
    if (vk->vkCreateGraphicsPipelines(vk->device, vk->pipe_cache, 1, &pci, NULL, &pipe) != VK_SUCCESS)
        return VK_NULL_HANDLE;

    uint32_t new_idx        = vk->num_pipes++;
    vk->pipes[new_idx].key  = *key;
    vk->pipes[new_idx].pipe = pipe;
    for (uint32_t probe = 0; probe < RVK_PIPE_HASH_SIZE; probe++) {
        uint32_t slot = (h + probe) & hmask;
        if (vk->pipe_hash[slot] == 0u) {
            vk->pipe_hash[slot] = (uint16_t) (new_idx + 1u);
            break;
        }
    }
    vk->pipe_cache_dirty = 1;
    vk->has_last_pipe    = 1;
    vk->last_pipe_key    = *key;
    vk->last_pipe        = pipe;
    return pipe;
}

static VkSampler
rvk_get_sampler_ex(radeon_vk_t *vk, uint32_t txfilter, uint32_t txformat_x, uint32_t num_mips, int is_r200)
{
    if (vk->has_last_sampler_raw
        && vk->last_samp_filt == txfilter
        && vk->last_samp_fmtx == txformat_x
        && vk->last_samp_mips == num_mips
        && vk->last_samp_r200 == is_r200)
        return vk->last_sampler;

    rvk_sampler_key_t key;
    memset(&key, 0, sizeof(key));

    uint32_t minf  = (txfilter >> 1) & 15u;
    key.mag_linear = txfilter & 1u;
    key.min_linear = (minf == 1u || minf == 6u || minf == 7u || minf == 9u || minf == 11u) ? 1u : 0u;
    key.mip_linear = (minf == 3u || minf == 7u || minf == 11u) ? 1u : 0u;
    key.has_mips   = (num_mips > 1u && (minf >= 2u && minf != 8u && minf != 9u)) ? 1u : 0u;
    key.wrap_s     = (txfilter >> 23) & 7u;
    key.wrap_t     = (txfilter >> 27) & 7u;
    uint32_t aniso = (txfilter >> 5) & 7u;
    key.max_aniso  = (vk->aniso_supported && (minf >= 8u && minf <= 11u)) ? (1u << aniso) : 1u;
    if (is_r200) {
        key.min_mip    = (txformat_x >> 12) & 15u;
        key.lod_bias_q = ((int32_t) txformat_x) >> 19; /* 5.8 signed fixed point (/256.0f) */
    } else {
        int8_t lb      = (int8_t) ((txfilter >> 8) & 0xffu);
        key.lod_bias_q = (int32_t) lb * 16; /* 4.4 -> scaled to /256.0f */
    }

    if (vk->has_last_sampler && memcmp(&vk->last_sampler_key, &key, sizeof(key)) == 0) {
        vk->has_last_sampler_raw = 1;
        vk->last_samp_filt       = txfilter;
        vk->last_samp_fmtx       = txformat_x;
        vk->last_samp_mips       = num_mips;
        vk->last_samp_r200       = is_r200;
        return vk->last_sampler;
    }

    for (uint32_t i = 0; i < vk->num_samplers; i++) {
        if (memcmp(&vk->samplers[i].key, &key, sizeof(key)) == 0) {
            vk->has_last_sampler     = 1;
            vk->last_sampler_key     = key;
            vk->last_sampler         = vk->samplers[i].sampler;
            vk->has_last_sampler_raw = 1;
            vk->last_samp_filt       = txfilter;
            vk->last_samp_fmtx       = txformat_x;
            vk->last_samp_mips       = num_mips;
            vk->last_samp_r200       = is_r200;
            return vk->samplers[i].sampler;
        }
    }

    if (vk->num_samplers >= RVK_MAX_SAMPLERS)
        return vk->dummy_sampler;

    VkSamplerCreateInfo sci = { 0 };
    sci.sType               = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter           = key.mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.minFilter           = key.min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.mipmapMode          = key.mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU        = rvk_map_wrap(key.wrap_s);
    sci.addressModeV        = rvk_map_wrap(key.wrap_t);
    sci.addressModeW        = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.mipLodBias          = (float) key.lod_bias_q / 256.0f;
    sci.anisotropyEnable    = (key.max_aniso > 1u) ? VK_TRUE : VK_FALSE;
    sci.maxAnisotropy       = (float) key.max_aniso;
    sci.minLod              = key.has_mips ? (float) key.min_mip : 0.0f;
    sci.maxLod              = key.has_mips ? VK_LOD_CLAMP_NONE : 0.0f;
    sci.borderColor         = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;

    VkSampler s = VK_NULL_HANDLE;
    if (vk->vkCreateSampler(vk->device, &sci, NULL, &s) != VK_SUCCESS)
        return vk->dummy_sampler;

    vk->samplers[vk->num_samplers].key     = key;
    vk->samplers[vk->num_samplers].sampler = s;
    vk->num_samplers++;
    vk->has_last_sampler = 1;
    vk->last_sampler_key = key;
    vk->last_sampler     = s;
    return s;
}

static VkSampler
rvk_get_sampler(radeon_vk_t *vk, uint32_t txfilter, uint32_t num_mips)
{
    return rvk_get_sampler_ex(vk, txfilter, 0u, num_mips, 0);
}

/* ------------------------------------------------------------------ */
/* Texture Decode / Upload / Cache.                                    */
/* ------------------------------------------------------------------ */
static inline uint64_t
rvk_vram_off_blocks_gen(const radeon_t *dev, uint32_t start, uint32_t total_bytes)
{
    if (total_bytes == 0u || dev->vram_size == 0u)
        return 0u;
    uint32_t end = start + total_bytes - 1u;
    if (end >= dev->vram_size)
        end = dev->vram_size - 1u;
    uint32_t b0  = (start >> 16) & RADEON_VRAM_BLOCK_MASK;
    uint32_t b1  = (end >> 16) & RADEON_VRAM_BLOCK_MASK;
    uint64_t sum = 0u;
    for (uint32_t b = b0; b <= b1; b++)
        sum += (uint64_t) dev->r3d.vram_block_gen[b];
    return sum;
}

static inline uint64_t
rvk_vram_blocks_gen(const radeon_t *dev, uint32_t mc_addr, uint32_t total_bytes)
{
    if (total_bytes == 0u || dev->vram_size == 0u)
        return 0u;
    return rvk_vram_off_blocks_gen(dev, radeon_mc_to_vram(dev, mc_addr), total_bytes);
}

static uint64_t
rvk_hash_tex_sample(radeon_t *dev, uint32_t mc_addr, uint32_t total_bytes)
{
    /* Fast sample hash across 2D-distributed offsets (never a power-of-two
       row-stride multiple, which would alias onto column x=0 transparent
       borders of sprites/HUD icons) so VRAM texture reuses always invalidate. */
    uint64_t h   = 14695981039346656037ull;
    uint32_t ndw = total_bytes >> 2;
    if (ndw == 0u)
        return h;

    uint32_t samples = (ndw < 72u) ? ndw : 72u;
    uint32_t step_dw = 1u;
    uint32_t idx     = 0u;
    if (ndw > 72u) {
        uint32_t q = ndw >> 6;
        /* Pick an odd stride ~0.84*(ndw/64) so 72 samples cover ~95% of the texture
           while sweeping across all columns and rows of any power-of-two texture. */
        step_dw = (q > 8u) ? ((q - (q >> 3) - (q >> 5) - 3u) | 1u) : ((q > 1u) ? (q | 1u) : 1u);
        if (step_dw == 0u)
            step_dw = 1u;
        idx = (ndw >> 7) & 31u;
    }

    if (radeon_mc_is_vram(dev, mc_addr)) {
        uint32_t base = radeon_mc_to_vram(dev, mc_addr);
        if (base + total_bytes <= dev->vram_size) {
            const uint32_t *vram32 = (const uint32_t *) &dev->svga.vram[base];
            for (uint32_t i = 0; i < samples && idx < ndw; i++, idx += step_dw) {
                h ^= (uint64_t) vram32[idx];
                h *= 1099511628211ull;
            }
            h ^= (uint64_t) vram32[ndw - 1u];
            h *= 1099511628211ull;
            return h;
        }
    }

    uint32_t       cur_pg  = 0xffffffffu;
    const uint8_t *cur_ptr = NULL;
    for (uint32_t i = 0; i < samples && idx < ndw; i++, idx += step_dw) {
        uint32_t a   = mc_addr + (idx << 2);
        uint32_t pg  = a & ~0x0fffu;
        uint32_t off = a & 0x0fffu;
        uint32_t dw;
        if (off <= 0x0ffcu) {
            if (pg != cur_pg) {
                cur_pg  = pg;
                cur_ptr = radeon_mc_page_ptr(dev, pg);
            }
            dw = cur_ptr ? *(const uint32_t *) (cur_ptr + off) : radeon_mc_readl(dev, a);
        } else {
            dw = radeon_mc_readl(dev, a);
        }
        h ^= (uint64_t) dw;
        h *= 1099511628211ull;
    }
    {
        uint32_t a   = mc_addr + ((ndw - 1u) << 2);
        uint32_t pg  = a & ~0x0fffu;
        uint32_t off = a & 0x0fffu;
        uint32_t dw;
        if (off <= 0x0ffcu) {
            if (pg != cur_pg) {
                cur_pg  = pg;
                cur_ptr = radeon_mc_page_ptr(dev, pg);
            }
            dw = cur_ptr ? *(const uint32_t *) (cur_ptr + off) : radeon_mc_readl(dev, a);
        } else {
            dw = radeon_mc_readl(dev, a);
        }
        h ^= (uint64_t) dw;
        h *= 1099511628211ull;
    }
    return h;
}

static uint32_t
rvk_tex_src_cpp(uint32_t fmt)
{
    switch (fmt) {
        case RADEON_TXFORMAT_I8:
        case RADEON_TXFORMAT_RGB332:
        case RADEON_TXFORMAT_Y8:
            return 1u;
        case RADEON_TXFORMAT_AI88:
        case RADEON_TXFORMAT_ARGB1555:
        case RADEON_TXFORMAT_RGB565:
        case RADEON_TXFORMAT_ARGB4444:
        case RADEON_TXFORMAT_VYUY422:
        case RADEON_TXFORMAT_YVYU422:
        case R200_TXFORMAT_DVDU88:
        case R200_TXFORMAT_LDVDU655:
            return 2u;
        case RADEON_TXFORMAT_ARGB8888:
        case RADEON_TXFORMAT_RGBA8888:
        case R200_TXFORMAT_LDVDU8888:
        case R200_TXFORMAT_GR1616:
        case R200_TXFORMAT_ABGR8888:
        case R200_TXFORMAT_BGR111110:
            return 4u;
        default:
            return 4u;
    }
}

static void
rvk_decode_tex_row(uint32_t fmt, const uint8_t *src, uint32_t *dst, uint32_t w)
{
    switch (fmt) {
        case RADEON_TXFORMAT_ARGB8888:
            memcpy(dst, src, w * 4u);
            break;
        case RADEON_TXFORMAT_RGBA8888:
            for (uint32_t x = 0; x < w; x++) {
                uint32_t v = ((const uint32_t *) src)[x];
                /* RGBA8888 (R in low byte or high?) -> BGRA8 */
                uint8_t r = (uint8_t) ((v >> 24) & 0xffu);
                uint8_t g = (uint8_t) ((v >> 16) & 0xffu);
                uint8_t b = (uint8_t) ((v >> 8) & 0xffu);
                uint8_t a = (uint8_t) (v & 0xffu);
                dst[x]    = ((uint32_t) a << 24) | ((uint32_t) r << 16) | ((uint32_t) g << 8) | b;
            }
            break;
        case RADEON_TXFORMAT_RGB565: {
            const uint16_t *p16 = (const uint16_t *) src;
            for (uint32_t x = 0; x < w; x++)
                dst[x] = rvk_lut_rgb565[p16[x]];
            break;
        }
        case RADEON_TXFORMAT_ARGB1555: {
            const uint16_t *p16 = (const uint16_t *) src;
            for (uint32_t x = 0; x < w; x++)
                dst[x] = rvk_lut_argb1555[p16[x]];
            break;
        }
        case RADEON_TXFORMAT_ARGB4444:
            for (uint32_t x = 0; x < w; x++) {
                uint16_t p = ((const uint16_t *) src)[x];
                uint32_t a = ((p >> 12) & 15u) * 17u;
                uint32_t r = ((p >> 8) & 15u) * 17u;
                uint32_t g = ((p >> 4) & 15u) * 17u;
                uint32_t b = (p & 15u) * 17u;
                dst[x]     = (a << 24) | (r << 16) | (g << 8) | b;
            }
            break;
        case RADEON_TXFORMAT_RGB332:
            for (uint32_t x = 0; x < w; x++) {
                uint8_t  p = src[x];
                uint32_t r = ((p >> 5) & 7u) * 255u / 7u;
                uint32_t g = ((p >> 2) & 7u) * 255u / 7u;
                uint32_t b = (p & 3u) * 255u / 3u;
                dst[x]     = 0xff000000u | (r << 16) | (g << 8) | b;
            }
            break;
        case RADEON_TXFORMAT_I8:
            for (uint32_t x = 0; x < w; x++) {
                uint32_t v = src[x];
                dst[x]     = (v << 24) | (v << 16) | (v << 8) | v;
            }
            break;
        case RADEON_TXFORMAT_Y8:
            for (uint32_t x = 0; x < w; x++) {
                uint32_t v = src[x];
                dst[x]     = 0xff000000u | (v << 16) | (v << 8) | v;
            }
            break;
        case RADEON_TXFORMAT_AI88:
            for (uint32_t x = 0; x < w; x++) {
                uint16_t p = ((const uint16_t *) src)[x];
                uint32_t v = p & 0xffu;
                uint32_t a = (p >> 8) & 0xffu;
                dst[x]     = (a << 24) | (v << 16) | (v << 8) | v;
            }
            break;
        case R200_TXFORMAT_DVDU88:
            /* R8G8B8A8_SNORM: R=du(s8), G=dv(s8), B=0, A=127 */
            for (uint32_t x = 0; x < w; x++) {
                uint8_t du = src[x * 2u + 0u];
                uint8_t dv = src[x * 2u + 1u];
                dst[x]     = (0x7fu << 24) | (0x00u << 16) | ((uint32_t) dv << 8) | du;
            }
            break;
        case R200_TXFORMAT_LDVDU655:
            /* R8G8B8A8_SNORM: R=du(s5), G=dv(s5), B=L(u6->s7), A=127 */
            for (uint32_t x = 0; x < w; x++) {
                uint16_t p  = ((const uint16_t *) src)[x];
                int8_t   du = (int8_t) (((int16_t) (p << 11)) >> 8);
                int8_t   dv = (int8_t) (((int16_t) ((p >> 5) << 11)) >> 8);
                uint8_t  l  = (uint8_t) (((p >> 10) & 63u) << 1);
                dst[x]      = (0x7fu << 24) | ((uint32_t) l << 16) | ((uint32_t) (uint8_t) dv << 8) | (uint8_t) du;
            }
            break;
        case R200_TXFORMAT_LDVDU8888:
            /* R8G8B8A8_SNORM: R=du(s8), G=dv(s8), B=L(u8->s7), A=127 */
            for (uint32_t x = 0; x < w; x++) {
                uint8_t du = src[x * 4u + 0u];
                uint8_t dv = src[x * 4u + 1u];
                uint8_t l  = src[x * 4u + 2u] >> 1;
                dst[x]     = (0x7fu << 24) | ((uint32_t) l << 16) | ((uint32_t) dv << 8) | du;
            }
            break;
        case R200_TXFORMAT_GR1616:
            for (uint32_t x = 0; x < w; x++) {
                uint32_t v = ((const uint32_t *) src)[x];
                uint32_t r = (v >> 8) & 0xffu;
                uint32_t g = (v >> 24) & 0xffu;
                dst[x]     = 0xff000000u | (r << 16) | (g << 8);
            }
            break;
        case R200_TXFORMAT_ABGR8888:
            for (uint32_t x = 0; x < w; x++) {
                uint32_t v = ((const uint32_t *) src)[x];
                uint32_t r = v & 0xffu;
                uint32_t g = (v >> 8) & 0xffu;
                uint32_t b = (v >> 16) & 0xffu;
                uint32_t a = (v >> 24) & 0xffu;
                dst[x]     = (a << 24) | (r << 16) | (g << 8) | b;
            }
            break;
        case R200_TXFORMAT_BGR111110:
            for (uint32_t x = 0; x < w; x++) {
                uint32_t v = ((const uint32_t *) src)[x];
                uint32_t r = ((v >> 0) & 0x7ffu) >> 3;
                uint32_t g = ((v >> 11) & 0x7ffu) >> 3;
                uint32_t b = ((v >> 22) & 0x3ffu) >> 2;
                dst[x]     = 0xff000000u | (r << 16) | (g << 8) | b;
            }
            break;
        default:
            memset(dst, 0xff, w * 4u);
            break;
    }
}

static void
rvk_tex_hash_insert(radeon_vk_t *vk, int slot, uint32_t mc_addr)
{
    uint32_t h = ((mc_addr >> 5) * 2654435761u) & (RVK_TEX_HASH_SIZE - 1u);
    for (uint32_t p = 0; p < RVK_TEX_HASH_SIZE; p++) {
        uint32_t idx = (h + p) & (RVK_TEX_HASH_SIZE - 1u);
        if (vk->tex_hash[idx].slot < 0) {
            vk->tex_hash[idx].slot    = (int16_t) slot;
            vk->tex_hash[idx].mc_addr = mc_addr;
            return;
        }
    }
}

static void
rvk_tex_hash_rebuild(radeon_vk_t *vk)
{
    for (uint32_t i = 0; i < RVK_TEX_HASH_SIZE; i++) {
        vk->tex_hash[i].slot    = -1;
        vk->tex_hash[i].mc_addr = 0u;
    }
    for (uint32_t i = 0; i < RVK_MAX_TEX_CACHE; i++) {
        if (vk->tex_cache[i].used)
            rvk_tex_hash_insert(vk, (int) i, vk->tex_cache[i].mc_addr);
    }
}

static void
rvk_free_tex_entry(radeon_vk_t *vk, rvk_tex_entry_t *e)
{
    if (!e->used)
        return;
    if (e->view)
        vk->vkDestroyImageView(vk->device, e->view, NULL);
    if (e->image)
        vk->vkDestroyImage(vk->device, e->image, NULL);
    if (e->mem)
        vk->vkFreeMemory(vk->device, e->mem, NULL);
    if (e->alt_view)
        vk->vkDestroyImageView(vk->device, e->alt_view, NULL);
    if (e->alt_image)
        vk->vkDestroyImage(vk->device, e->alt_image, NULL);
    if (e->alt_mem)
        vk->vkFreeMemory(vk->device, e->alt_mem, NULL);
    memset(e, 0, sizeof(*e));
    memset(vk->dset_cache, 0, sizeof(vk->dset_cache));
    vk->dset_dirty[0] = 1;
    vk->dset_dirty[1] = 1;
    memset(vk->last_tex_valid, 0, sizeof(vk->last_tex_valid));
}

static int
rvk_alloc_tex_image(radeon_vk_t *vk, uint32_t w, uint32_t h, uint32_t num_mips,
                    int is_cube, VkFormat vk_fmt,
                    VkImage *out_img, VkDeviceMemory *out_mem, VkImageView *out_view)
{
    uint32_t          num_faces = is_cube ? 6u : 1u;
    VkImageCreateInfo ici       = { 0 };
    ici.sType                   = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.flags                   = is_cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0u;
    ici.imageType               = VK_IMAGE_TYPE_2D;
    ici.format                  = vk_fmt;
    ici.extent.width            = w;
    ici.extent.height           = h;
    ici.extent.depth            = 1;
    ici.mipLevels               = num_mips;
    ici.arrayLayers             = num_faces;
    ici.samples                 = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling                  = VK_IMAGE_TILING_OPTIMAL;
    ici.usage                   = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.sharingMode             = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout           = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage img = VK_NULL_HANDLE;
    if (vk->vkCreateImage(vk->device, &ici, NULL, &img) != VK_SUCCESS)
        return 0;

    VkMemoryRequirements mr;
    vk->vkGetImageMemoryRequirements(vk->device, img, &mr);
    uint32_t mt = rvk_find_mem_type(vk, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX)
        mt = rvk_find_mem_type(vk, mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo mai = { 0 };
    mai.sType                = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize       = mr.size;
    mai.memoryTypeIndex      = mt;
    VkDeviceMemory mem       = VK_NULL_HANDLE;
    if (vk->vkAllocateMemory(vk->device, &mai, NULL, &mem) != VK_SUCCESS) {
        vk->vkDestroyImage(vk->device, img, NULL);
        return 0;
    }
    vk->vkBindImageMemory(vk->device, img, mem, 0);

    VkImageViewCreateInfo ivci           = { 0 };
    ivci.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image                           = img;
    ivci.viewType                        = is_cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
    ivci.format                          = vk_fmt;
    ivci.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.baseMipLevel   = 0;
    ivci.subresourceRange.levelCount     = num_mips;
    ivci.subresourceRange.baseArrayLayer = 0;
    ivci.subresourceRange.layerCount     = num_faces;
    VkImageView view                     = VK_NULL_HANDLE;
    if (vk->vkCreateImageView(vk->device, &ivci, NULL, &view) != VK_SUCCESS) {
        vk->vkDestroyImage(vk->device, img, NULL);
        vk->vkFreeMemory(vk->device, mem, NULL);
        return 0;
    }

    *out_img  = img;
    *out_mem  = mem;
    *out_view = view;
    return 1;
}

static void
rvk_swap_tex_backing(radeon_vk_t *vk, rvk_tex_entry_t *e)
{
    VkImage        tmp_img   = e->image;
    VkDeviceMemory tmp_mem   = e->mem;
    VkImageView    tmp_view  = e->view;
    uint64_t       tmp_batch = e->last_batch_id;
    e->image                 = e->alt_image;
    e->mem                   = e->alt_mem;
    e->view                  = e->alt_view;
    e->last_batch_id         = e->alt_batch_id;
    e->alt_image             = tmp_img;
    e->alt_mem               = tmp_mem;
    e->alt_view              = tmp_view;
    e->alt_batch_id          = tmp_batch;
    for (int u = 0; u < 6; u++) {
        if (vk->last_tex_valid[u] && vk->last_tex_view[u] == tmp_view)
            vk->last_tex_valid[u] = 0;
    }
}

static void
rvk_prepare_tex_reuse(radeon_t *dev, radeon_vk_t *vk, rvk_tex_entry_t *e)
{
    int cur_active    = (vk->num_draws > 0u || vk->num_tex_uploads > 0u || vk->cmd_recording);
    int busy_inflight = (vk->inflight && e->last_batch_id == vk->inflight_batch_id);
    int busy_current  = (cur_active && e->last_batch_id == vk->batch_id);
    if (!busy_inflight && !busy_current)
        return;

    /* Lazily allocate a second backing image for dynamic/animated textures so
       per-frame or mid-frame updates ping-pong without stalling the GPU pipeline. */
    if (!e->alt_image) {
        if (rvk_alloc_tex_image(vk, e->w, e->h, e->num_mips, e->is_cube, e->vk_fmt,
                                &e->alt_image, &e->alt_mem, &e->alt_view)) {
            e->alt_batch_id = 0u;
        }
    }
    if (e->alt_image) {
        int alt_inflight = (vk->inflight && e->alt_batch_id == vk->inflight_batch_id);
        int alt_current  = (cur_active && e->alt_batch_id == vk->batch_id);
        if (!alt_inflight && !alt_current) {
            rvk_swap_tex_backing(vk, e);
            return;
        }
        if (alt_inflight && !alt_current) {
            rvk_finish_inflight(dev);
            rvk_swap_tex_backing(vk, e);
            return;
        }
    }

    if (busy_inflight)
        rvk_finish_inflight(dev);
    if (busy_current)
        radeon_vk_flush_ex(dev, 0, 1, 0);
}

static void
rvk_detile_r100_mip(const uint8_t *src, uint8_t *dst,
                    uint32_t row_bytes, uint32_t rows,
                    int macro_tile, int micro_tile)
{
    if (macro_tile && (row_bytes >= 128u) && ((row_bytes & 127u) == 0u)
        && (rows >= 16u) && ((rows & 15u) == 0u)) {
        uint32_t tiles_x = row_bytes >> 7;
        uint32_t tiles_y = rows >> 4;
        int      swizzle = (tiles_x >= 2u) && ((tiles_x & 1u) == 0u);
        for (uint32_t ty = 0; ty < tiles_y; ty++) {
            for (uint32_t tx = 0; tx < tiles_x; tx++) {
                uint32_t       tx_swiz = swizzle ? (tx ^ (ty & 1u)) : tx;
                const uint8_t *m_src   = src + (((ty * tiles_x) + tx_swiz) << 11);
                if (micro_tile) {
                    for (uint32_t uy = 0; uy < 8u; uy++) {
                        uint32_t y0 = (ty << 4) + (uy << 1);
                        for (uint32_t ux = 0; ux < 8u; ux++) {
                            const uint8_t *u_src = m_src + ((uy * 8u + ux) << 5);
                            uint32_t       x0    = (tx << 7) + (ux << 4);
                            memcpy(dst + y0 * row_bytes + x0, u_src, 16u);
                            memcpy(dst + (y0 + 1u) * row_bytes + x0, u_src + 16u, 16u);
                        }
                    }
                } else {
                    for (uint32_t ly = 0; ly < 16u; ly++)
                        memcpy(dst + ((ty << 4) + ly) * row_bytes + (tx << 7), m_src + (ly << 7), 128u);
                }
            }
        }
        return;
    }

    if (micro_tile && (row_bytes >= 16u) && ((row_bytes & 15u) == 0u)) {
        uint32_t u_cols = row_bytes >> 4;
        uint32_t u_rows = (rows + 1u) >> 1;
        for (uint32_t uy = 0; uy < u_rows; uy++) {
            uint32_t y0 = uy << 1;
            for (uint32_t ux = 0; ux < u_cols; ux++) {
                const uint8_t *u_src = src + ((uy * u_cols + ux) << 5);
                uint32_t       x0    = ux << 4;
                memcpy(dst + y0 * row_bytes + x0, u_src, 16u);
                if (y0 + 1u < rows)
                    memcpy(dst + (y0 + 1u) * row_bytes + x0, u_src + 16u, 16u);
            }
        }
        return;
    }

    memcpy(dst, src, row_bytes * rows);
}

static VkImageView
rvk_get_texture(radeon_t *dev, int unit, uint32_t *out_w, uint32_t *out_h,
                uint32_t *out_img_w, uint32_t *out_img_h, uint32_t *out_mips)
{
    radeon_vk_t *vk      = dev->r3d.vk;
    uint32_t     raw_off = dev->r3d.tex[unit].offset;
    uint32_t     txfmt   = dev->r3d.tex[unit].format;
    uint32_t     txfilt  = dev->r3d.tex[unit].filter;
    uint32_t     txsize  = dev->r3d.tex[unit].tex_size;
    uint32_t     txpitch = dev->r3d.tex[unit].tex_pitch;

    /* Ultra-fast per-unit cache hit for consecutive draws using the same static VRAM texture */
    if (vk->last_tex_valid[unit]
        && vk->last_tex_off[unit] == raw_off
        && vk->last_tex_fmt[unit] == txfmt
        && vk->last_tex_filt[unit] == txfilt
        && vk->last_tex_size[unit] == txsize
        && vk->last_tex_pitch[unit] == txpitch
        && rvk_vram_blocks_gen(dev, vk->last_tex_mc[unit], vk->last_tex_span[unit]) == vk->last_tex_bgen[unit]) {
        *out_w     = vk->last_tex_w[unit];
        *out_h     = vk->last_tex_h[unit];
        *out_img_w = vk->last_tex_w[unit];
        *out_img_h = vk->last_tex_h[unit];
        *out_mips  = vk->last_tex_mips[unit];
        return vk->last_tex_view[unit];
    }

    uint32_t     mc_addr = raw_off & RADEON_TXO_OFFSET_MASK;
    uint32_t     fmt     = txfmt & RADEON_TXFORMAT_FORMAT_MASK;
    uint32_t     minf    = (txfilt >> 1) & 15u;
    uint32_t     max_mip = (txfilt >> 16) & 15u;
    int          has_mip = (max_mip > 0u && minf >= 2u && minf != 8u && minf != 9u);
    int          npot    = !!(txfmt & RADEON_TXFORMAT_NON_POWER2) && !has_mip;
    uint32_t     w, h, pitch, num_mips;

    if (npot) {
        w        = (dev->r3d.tex[unit].tex_size & 0x7ffu) + 1u;
        h        = ((dev->r3d.tex[unit].tex_size >> 16) & 0x7ffu) + 1u;
        pitch    = (dev->r3d.tex[unit].tex_pitch & 0x3fe0u) + 32u;
        num_mips = 1u;
    } else {
        uint32_t lw = (txfmt >> RADEON_TXFORMAT_WIDTH_SHIFT) & 15u;
        uint32_t lh = (txfmt >> RADEON_TXFORMAT_HEIGHT_SHIFT) & 15u;
        if (lw > 11u)
            lw = 11u;
        if (lh > 11u)
            lh = 11u;
        w        = 1u << lw;
        h        = 1u << lh;
        pitch    = 0u;
        if (minf >= 2u && minf != 8u && minf != 9u) {
            num_mips     = max_mip + 1u;
            uint32_t lim = 1u;
            uint32_t tw = w, th = h;
            while (tw > 1u || th > 1u) {
                tw = (tw > 1u) ? (tw >> 1) : 1u;
                th = (th > 1u) ? (th >> 1) : 1u;
                lim++;
            }
            if (num_mips > lim)
                num_mips = lim;
        } else {
            num_mips = 1u;
        }
    }

    if (w > 2048u)
        w = 2048u;
    if (h > 2048u)
        h = 2048u;

    *out_w     = w;
    *out_h     = h;
    *out_img_w = w;
    *out_img_h = h;
    *out_mips  = num_mips;

    if (!mc_addr)
        return vk->dummy_view;

    /* Render-to-texture coherency:
       1. If sampling the exact RT currently accumulating draws, flush it on GPU first.
       2. Fast path: if sampling an exact GPU-resident RT slot (e.g. 128x128 cubemap
          face or offscreen RT), sample its VkImageView directly on GPU with ZERO
          VRAM readback, ZERO fence waits, ZERO hashing, and ZERO texture re-upload!
       3. Fallback: if sampling a sub-region or mismatched format of a vram_dirty RT
          or direct_fb slot, materialize/sync to VRAM and proceed with the normal path. */
    if (vk->num_draws > 0u && vk->batch_color_offset) {
        uint32_t col_sz = (vk->batch_color_pitch >= vk->rt_w ? vk->batch_color_pitch : vk->rt_w) * 4u * vk->rt_h;
        if (mc_addr >= vk->batch_color_offset && mc_addr < vk->batch_color_offset + col_sz)
            radeon_vk_flush(dev);
    }
    rvk_save_cur_rt(vk);
    if ((vk->rt_exact_bloom & (1ull << ((mc_addr >> 12) & 63u))) != 0u) {
        for (uint32_t widx = 0; widx < 2u; widx++) {
            uint64_t lm = vk->rt_live_mask[widx];
            while (lm) {
                uint32_t bit = (uint32_t) __builtin_ctzll(lm);
                lm &= lm - 1u;
                uint32_t       i = (widx << 6) | bit;
                rvk_rt_slot_t *s = &vk->rt_slots[i];
                if (!s->gpu_color_valid || !s->gpu_color_off || s->color_view == VK_NULL_HANDLE)
                    continue;
                if (s->gpu_color_off == mc_addr && num_mips == 1u
                    && ((s->w == w && s->h == h)
                        || (npot && s->w >= w && s->h >= h
                            && (s->w - w) <= 64u && (s->h - h) <= 64u
                            && (pitch == 0u || pitch == s->gpu_color_pitch * rvk_color_cpp(s->gpu_color_fmt))))
                    && (int) i != vk->cur_rt_idx
                    && ((s->gpu_color_fmt == RADEON_COLOR_FORMAT_ARGB8888 && fmt == RADEON_TXFORMAT_ARGB8888)
                        || (s->gpu_color_fmt == RADEON_COLOR_FORMAT_RGB565 && fmt == RADEON_TXFORMAT_RGB565)
                        || (s->gpu_color_fmt == RADEON_COLOR_FORMAT_ARGB1555 && fmt == RADEON_TXFORMAT_ARGB1555)
                        || (s->gpu_color_fmt == RADEON_COLOR_FORMAT_ARGB4444 && fmt == RADEON_TXFORMAT_ARGB4444))) {
                    s->last_used = ++vk->rt_lru_tick;
                    *out_w       = w;
                    *out_h       = h;
                    *out_img_w   = s->w;
                    *out_img_h   = s->h;
                    return s->color_view;
                }
            }
        }
    }
    if (vk->inflight && vk->inflight_has_rb) {
        uint32_t col_sz = (vk->inflight_rb_pitch >= vk->inflight_rb_w ? vk->inflight_rb_pitch : vk->inflight_rb_w) * 4u * vk->inflight_rb_h;
        if (mc_addr >= vk->inflight_rb_mc && mc_addr < vk->inflight_rb_mc + col_sz)
            rvk_finish_inflight(dev);
    }
    if (vk->cur_rt_idx >= 0 && vk->vram_dirty && vk->gpu_color_valid && vk->gpu_color_off)
        rvk_save_cur_rt(vk);
    for (uint32_t widx = 0; widx < 2u; widx++) {
        uint64_t dm = vk->rt_dirty_mask[widx];
        while (dm) {
            uint32_t       bit = (uint32_t) __builtin_ctzll(dm);
            dm                &= dm - 1ull;
            uint32_t       i   = (widx << 6) | bit;
            rvk_rt_slot_t *s   = &vk->rt_slots[i];
            if (!s->gpu_color_valid || !s->gpu_color_off || !s->vram_dirty) {
                vk->rt_dirty_mask[widx] &= ~(1ull << bit);
                continue;
            }
            uint32_t col_sz = (s->gpu_color_pitch >= s->w ? s->gpu_color_pitch : s->w) * 4u * s->h;
            if (mc_addr >= s->gpu_color_off && mc_addr < s->gpu_color_off + col_sz) {
                int mat = 0;
                for (int df = 0; df < 2; df++) {
                    if (dev->r3d.direct_fb[df].valid && dev->r3d.direct_fb[df].mc == s->gpu_color_off
                        && vk->dfb_render_gen[df] == s->render_gen) {
                        radeon_vk_materialize_direct_fb_slot(dev, df);
                        mat = 1;
                        break;
                    }
                }
                if (!mat) {
                    for (int df = 0; df < 2; df++) {
                        if (dev->r3d.direct_fb[df].valid && dev->r3d.direct_fb[df].mc == s->gpu_color_off) {
                            if (dev->scan_busy && dev->scan_dfb_slot == df) {
                                radeon_display_scanout_wait(dev);
                                dev->scan_frame_active = 0;
                            }
                            dev->r3d.direct_fb[df].valid = 0;
                            vk->dfb_render_gen[df]       = 0u;
                        }
                    }
                    rvk_sync_slot_vram(dev, (int) i);
                }
            }
        }
    }
    for (int s = 0; s < 2; s++) {
        if (dev->r3d.direct_fb[s].valid
            && mc_addr >= dev->r3d.direct_fb[s].mc
            && mc_addr < dev->r3d.direct_fb[s].mc + dev->r3d.direct_fb[s].size)
            radeon_vk_materialize_direct_fb_slot(dev, s);
    }

    int      is_dxt     = (fmt == RADEON_TXFORMAT_DXT1 || fmt == RADEON_TXFORMAT_DXT23 || fmt == RADEON_TXFORMAT_DXT45);
    uint32_t block_sz   = (fmt == RADEON_TXFORMAT_DXT1) ? 8u : 16u;
    uint32_t cpp        = rvk_tex_src_cpp(fmt);
    /* R100 mip levels are padded to 16-byte minimum row stride and at least
       2 rows (or 2 block-rows for DXT) so every mip starts on a 32-byte micro-tile boundary. */
    uint32_t level0_sz  = is_dxt
        ? (rvk_align_up(((w + 3u) / 4u) * block_sz, 16u) * ((h + 3u) / 4u))
        : ((pitch ? pitch : rvk_align_up(w * cpp, 16u)) * h);
    int      is_vram         = radeon_mc_is_vram(dev, mc_addr);
    /* VRAM textures are stored linearly in our emulated VRAM (2D BLT and LFB surface
       apertures both keep VRAM linear), whereas AGP textures are CPU-tiled directly in
       system RAM by the driver according to PP_TXOFFSET's MACRO/MICRO_TILE bits. */
    uint32_t tile_mode       = (!is_vram && !npot)
        ? (raw_off & (RADEON_TXO_MACRO_TILE | RADEON_TXO_MICRO_TILE))
        : 0u;
    uint32_t span_sz         = level0_sz;
    if (num_mips > 1u) {
        span_sz = 0u;
        for (uint32_t m = 0; m < num_mips; m++) {
            uint32_t mw = (w >> m) ? (w >> m) : 1u;
            uint32_t mh = (h >> m) ? (h >> m) : 1u;
            if (is_dxt) {
                uint32_t wb      = (mw + 3u) / 4u;
                uint32_t hb      = (mh + 3u) / 4u;
                uint32_t src_row = rvk_align_up(wb * block_sz, 16u);
                uint32_t hb_pad  = (hb < 2u) ? 2u : hb;
                span_sz += src_row * hb_pad;
            } else {
                uint32_t row_bytes = (m == 0 && pitch) ? pitch : rvk_align_up(mw * cpp, 16u);
                uint32_t mh_pad    = (mh < 2u) ? 2u : mh;
                span_sz += row_bytes * mh_pad;
            }
        }
    }
    uint64_t cur_block_gen   = is_vram ? rvk_vram_blocks_gen(dev, mc_addr, span_sz) : 0u;
    uint64_t hash            = 0u;
    int      have_hash       = 0;

    /* O(1) hash table lookup; skip VRAM sample hashing when the texture's 64KB VRAM blocks are untouched. */
    int      reuse_slot = -1;
    uint32_t bucket     = ((mc_addr >> 5) * 2654435761u) & (RVK_TEX_HASH_SIZE - 1u);
    for (uint32_t p = 0; p < RVK_TEX_HASH_SIZE; p++) {
        uint32_t hidx = (bucket + p) & (RVK_TEX_HASH_SIZE - 1u);
        int16_t  slot = vk->tex_hash[hidx].slot;
        if (slot < 0)
            break;
        if (vk->tex_hash[hidx].mc_addr != mc_addr)
            continue;
        rvk_tex_entry_t *e = &vk->tex_cache[slot];
        if (e->used && e->mc_addr == mc_addr && e->fmt == fmt
            && e->w == w && e->h == h && e->pitch == pitch
            && e->num_mips == num_mips && e->tile_mode == tile_mode) {
            if (is_vram && e->verified_block_gen == cur_block_gen) {
                e->last_used             = ++vk->tex_lru_tick;
                e->last_batch_id         = vk->batch_id;
                vk->last_tex_valid[unit] = 1;
                vk->last_tex_off[unit]   = raw_off;
                vk->last_tex_fmt[unit]   = txfmt;
                vk->last_tex_filt[unit]  = txfilt;
                vk->last_tex_size[unit]  = txsize;
                vk->last_tex_pitch[unit] = txpitch;
                vk->last_tex_mc[unit]    = mc_addr;
                vk->last_tex_span[unit]  = span_sz;
                vk->last_tex_bgen[unit]  = cur_block_gen;
                vk->last_tex_view[unit]  = e->view;
                vk->last_tex_w[unit]     = w;
                vk->last_tex_h[unit]     = h;
                vk->last_tex_mips[unit]  = num_mips;
                return e->view;
            }
            if (!have_hash) {
                hash      = rvk_hash_tex_sample(dev, mc_addr, level0_sz);
                have_hash = 1;
            }
            if (e->hash == hash) {
                e->verified_block_gen = cur_block_gen;
                e->last_used          = ++vk->tex_lru_tick;
                e->last_batch_id      = vk->batch_id;
                return e->view;
            }
            reuse_slot = (int) slot;
            break;
        }
    }
    if (!have_hash)
        hash = rvk_hash_tex_sample(dev, mc_addr, level0_sz);

    /* Check staging & upload queue room; flush if needed */
    uint32_t total_upload_bytes = 0;
    for (uint32_t m = 0; m < num_mips; m++) {
        uint32_t mw = (w >> m) ? (w >> m) : 1u;
        uint32_t mh = (h >> m) ? (h >> m) : 1u;
        if (is_dxt && vk->bc_supported)
            total_upload_bytes += rvk_align_up(((mw + 3u) / 4u) * ((mh + 3u) / 4u) * block_sz, 16u);
        else
            total_upload_bytes += rvk_align_up(mw * mh * 4u, 16u);
    }

    if (vk->tex_staging_used + total_upload_bytes > vk->tex_staging_limit) {
        radeon_vk_flush_ex(dev, 0, 1, 1);
    } else if (vk->num_tex_uploads + num_mips > RVK_MAX_TEX_UPLOADS) {
        radeon_vk_flush_ex(dev, 0, 0, 0);
    }
    if (total_upload_bytes > (vk->tex_staging.size >> 1))
        return vk->dummy_view;

    VkFormat vk_fmt = VK_FORMAT_B8G8R8A8_UNORM;
    if (is_dxt && vk->bc_supported) {
        if (fmt == RADEON_TXFORMAT_DXT1)
            vk_fmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        else if (fmt == RADEON_TXFORMAT_DXT23)
            vk_fmt = VK_FORMAT_BC2_UNORM_BLOCK;
        else
            vk_fmt = VK_FORMAT_BC3_UNORM_BLOCK;
    }

    rvk_tex_entry_t *e        = NULL;
    int              new_slot = -1;
    if (reuse_slot >= 0) {
        e = &vk->tex_cache[reuse_slot];
        rvk_prepare_tex_reuse(dev, vk, e);
    } else {
        int      slot     = -1;
        uint64_t best_lru = UINT64_MAX;
        for (uint32_t i = 0; i < RVK_MAX_TEX_CACHE; i++) {
            if (!vk->tex_cache[i].used) {
                slot = (int) i;
                break;
            }
            if (vk->tex_cache[i].last_used < best_lru) {
                best_lru = vk->tex_cache[i].last_used;
                slot     = (int) i;
            }
        }
        if (vk->tex_cache[slot].used) {
            rvk_tex_entry_t *ev          = &vk->tex_cache[slot];
            int              ev_inflight = (vk->inflight
                                            && (ev->last_batch_id == vk->inflight_batch_id
                                                || (ev->alt_image && ev->alt_batch_id == vk->inflight_batch_id)));
            int              ev_current  = ((vk->num_draws > 0u || vk->num_tex_uploads > 0u || vk->cmd_recording)
                                            && (ev->last_batch_id == vk->batch_id
                                                || (ev->alt_image && ev->alt_batch_id == vk->batch_id)));
            if (ev_inflight)
                rvk_finish_inflight(dev);
            if (ev_current)
                radeon_vk_flush_ex(dev, 0, 1, 0);
            rvk_worker_wait_idle(vk);
            rvk_free_tex_entry(vk, ev);
            rvk_tex_hash_rebuild(vk);
        }
        new_slot = slot;

        e = &vk->tex_cache[slot];
        if (!rvk_alloc_tex_image(vk, w, h, num_mips, 0, vk_fmt, &e->image, &e->mem, &e->view))
            return vk->dummy_view;
    }

    /* Stage each mip level into tex_staging */
    uint64_t t_tex0   = radeon_do_log ? rvk_now_us() : 0u;
    uint32_t src_addr = mc_addr;
    uint8_t  row_tmp[8192];

    for (uint32_t m = 0; m < num_mips; m++) {
        uint32_t mw          = (w >> m) ? (w >> m) : 1u;
        uint32_t mh          = (h >> m) ? (h >> m) : 1u;
        uint32_t stg_off     = rvk_align_up(vk->tex_staging_used, 16u);
        uint8_t *dst         = (uint8_t *) vk->tex_staging.mapped + stg_off;
        int      src_is_vram = radeon_mc_is_vram(dev, src_addr);
        uint32_t vram_off    = src_is_vram ? radeon_mc_to_vram(dev, src_addr) : 0u;

        if (is_dxt && vk->bc_supported) {
            uint32_t wb      = (mw + 3u) / 4u;
            uint32_t hb      = (mh + 3u) / 4u;
            uint32_t dst_row = wb * block_sz;
            uint32_t src_row = rvk_align_up(dst_row, 16u);
            uint32_t hb_pad  = (hb < 2u) ? 2u : hb;
            if (src_is_vram && vram_off + src_row * hb <= dev->vram_size) {
                if (src_row == dst_row) {
                    memcpy(dst, &dev->svga.vram[vram_off], dst_row * hb);
                } else {
                    for (uint32_t by = 0; by < hb; by++)
                        memcpy(dst + by * dst_row, &dev->svga.vram[vram_off + by * src_row], dst_row);
                }
            } else if (!src_is_vram && tile_mode != 0u) {
                uint32_t mip_bytes = src_row * hb_pad;
                uint8_t *tbuf      = (uint8_t *) malloc(mip_bytes);
                if (tbuf) {
                    radeon_mc_read_bytes(dev, src_addr, tbuf, mip_bytes);
                    int macro_on = !!(tile_mode & RADEON_TXO_MACRO_TILE);
                    int micro_on = !!(tile_mode & RADEON_TXO_MICRO_TILE);
                    if (src_row == dst_row) {
                        rvk_detile_r100_mip(tbuf, dst, src_row, hb, macro_on, micro_on);
                    } else {
                        uint8_t *lbuf = (uint8_t *) malloc(mip_bytes);
                        if (lbuf) {
                            rvk_detile_r100_mip(tbuf, lbuf, src_row, hb, macro_on, micro_on);
                            for (uint32_t by = 0; by < hb; by++)
                                memcpy(dst + by * dst_row, lbuf + by * src_row, dst_row);
                            free(lbuf);
                        }
                    }
                    free(tbuf);
                }
            } else {
                for (uint32_t by = 0; by < hb; by++)
                    radeon_mc_read_bytes(dev, src_addr + by * src_row, dst + by * dst_row, dst_row);
            }
            src_addr += src_row * hb_pad;
            vk->tex_staging_used = stg_off + dst_row * hb;
        } else {
            uint32_t row_bytes = (m == 0 && pitch) ? pitch : rvk_align_up(mw * cpp, 16u);
            uint32_t mh_pad    = (mh < 2u) ? 2u : mh;
            if (src_is_vram && vram_off + row_bytes * mh <= dev->vram_size) {
                const uint8_t *vsrc = &dev->svga.vram[vram_off];
                for (uint32_t y = 0; y < mh; y++)
                    rvk_decode_tex_row(fmt, vsrc + y * row_bytes, (uint32_t *) (dst + y * mw * 4u), mw);
            } else if (!src_is_vram && tile_mode != 0u) {
                uint32_t mip_bytes = row_bytes * mh_pad;
                uint8_t *tbuf      = (uint8_t *) malloc(mip_bytes);
                uint8_t *lbuf      = (uint8_t *) malloc(mip_bytes);
                if (tbuf && lbuf) {
                    radeon_mc_read_bytes(dev, src_addr, tbuf, mip_bytes);
                    rvk_detile_r100_mip(tbuf, lbuf, row_bytes, mh,
                                        !!(tile_mode & RADEON_TXO_MACRO_TILE),
                                        !!(tile_mode & RADEON_TXO_MICRO_TILE));
                    for (uint32_t y = 0; y < mh; y++)
                        rvk_decode_tex_row(fmt, lbuf + y * row_bytes, (uint32_t *) (dst + y * mw * 4u), mw);
                }
                free(lbuf);
                free(tbuf);
            } else {
                uint32_t copy_bytes = mw * cpp;
                if (copy_bytes > sizeof(row_tmp))
                    copy_bytes = sizeof(row_tmp);
                for (uint32_t y = 0; y < mh; y++) {
                    radeon_mc_read_bytes(dev, src_addr + y * row_bytes, row_tmp, copy_bytes);
                    rvk_decode_tex_row(fmt, row_tmp, (uint32_t *) (dst + y * mw * 4u), mw);
                }
            }
            src_addr += row_bytes * mh_pad;
            vk->tex_staging_used = stg_off + mw * mh * 4u;
        }

        rvk_tex_upload_t *up = &vk->tex_uploads[vk->num_tex_uploads++];
        up->image            = e->image;
        up->src_img          = VK_NULL_HANDLE;
        up->w                = mw;
        up->h                = mh;
        up->src_x            = 0;
        up->src_y            = 0;
        up->dst_x            = 0;
        up->dst_y            = 0;
        up->mip_level        = m;
        up->array_layer      = 0u;
        up->staging_offset   = stg_off;
        up->preserve_dst     = 0u;
    }

    if (radeon_do_log)
        vk->perf_tex_us += rvk_now_us() - t_tex0;
    vk->perf_tex_up++;

    e->used               = 1;
    e->is_cube            = 0;
    e->mc_addr            = mc_addr;
    e->fmt                = fmt;
    e->w                  = w;
    e->h                  = h;
    e->pitch              = pitch;
    e->num_mips           = num_mips;
    e->tile_mode          = tile_mode;
    e->hash               = hash;
    e->span_sz            = span_sz;
    e->verified_block_gen = cur_block_gen;
    e->verified_cp_gen    = dev->r3d.cp_drain_gen;
    e->verified_tex_gen   = dev->r3d.tex_gen;
    e->vk_fmt             = vk_fmt;
    e->last_used          = ++vk->tex_lru_tick;
    e->last_batch_id      = vk->batch_id;
    if (new_slot >= 0)
        rvk_tex_hash_insert(vk, new_slot, mc_addr);
    return e->view;
}

static VkImageView
rvk_get_r200_texture(radeon_t *dev, int unit, uint32_t *out_w, uint32_t *out_h,
                     uint32_t *out_img_w, uint32_t *out_img_h,
                     uint32_t *out_mips, int *out_is_cube)
{
    radeon_vk_t *vk      = dev->r3d.vk;
    uint32_t     raw_off = dev->r200.tex[unit].offset;
    uint32_t     txfmt   = dev->r200.tex[unit].format;
    uint32_t     txfmtx  = dev->r200.tex[unit].format_x;
    uint32_t     txfilt  = dev->r200.tex[unit].filter;
    uint32_t     txsize  = dev->r200.tex[unit].size;
    uint32_t     txpitch = dev->r200.tex[unit].pitch;
    int          mp_en   = !!(dev->r3d.pp_cntl & R200_PP_CNTL_MULTI_PASS_ENABLE);
    int          p2_cube = !!((dev->r3d.pp_cntl >> (4 + unit)) & 1u) && (((txfmtx >> 16) & 7u) == 1u);
    int          p1_cube = mp_en && !!((dev->r200.pp_cntl_x >> unit) & 1u)
        && (((dev->r200.tex[unit].multi_ctl >> 1) & 7u) == 1u);
    int          is_cube = !!(txfmt & RADEON_TXFORMAT_CUBIC_MAP_ENABLE) || p2_cube || p1_cube;
    *out_is_cube         = is_cube;

    /* Per-unit static VRAM / same-CP-drain AGP fast path (2D + cubemaps) — check BEFORE decoding dims/mips */
    if (vk->last_tex_valid[unit]
        && vk->last_tex_is_cube[unit] == (uint8_t) is_cube
        && vk->last_tex_off[unit] == raw_off
        && vk->last_tex_fmt[unit] == txfmt
        && vk->last_tex_filt[unit] == txfilt
        && vk->last_tex_size[unit] == txsize
        && vk->last_tex_pitch[unit] == txpitch
        && (!is_cube || memcmp(vk->last_tex_cubic_off[unit], dev->r200.tex[unit].cubic_offset, 5 * sizeof(uint32_t)) == 0)) {
        if (vk->last_tex_is_vram[unit]) {
            if (vk->last_tex_gen[unit] == dev->r3d.tex_gen
                || (!is_cube && rvk_vram_blocks_gen(dev, vk->last_tex_mc[unit], vk->last_tex_span[unit]) == vk->last_tex_bgen[unit])) {
                vk->last_tex_gen[unit] = dev->r3d.tex_gen;
                *out_w                 = vk->last_tex_w[unit];
                *out_h                 = vk->last_tex_h[unit];
                *out_img_w             = vk->last_tex_w[unit];
                *out_img_h             = vk->last_tex_h[unit];
                *out_mips              = vk->last_tex_mips[unit];
                return vk->last_tex_view[unit];
            }
        } else if (vk->last_tex_cp_gen[unit] == dev->r3d.cp_drain_gen && dev->r3d.cp_drain_gen != 0u) {
            *out_w     = vk->last_tex_w[unit];
            *out_h     = vk->last_tex_h[unit];
            *out_img_w = vk->last_tex_w[unit];
            *out_img_h = vk->last_tex_h[unit];
            *out_mips  = vk->last_tex_mips[unit];
            return vk->last_tex_view[unit];
        }
    }

    uint32_t mc_addr = raw_off & RADEON_TXO_OFFSET_MASK;
    uint32_t fmt     = txfmt & RADEON_TXFORMAT_FORMAT_MASK;
    uint32_t minf    = (txfilt >> 1) & 15u;
    uint32_t max_mip = (txfilt >> 16) & 15u;
    /* R200 hardware NPOT (NON_POWER2 / TXSIZE) textures cannot be cubemaps or
       mipmapped; mipmapped POT textures always use PP_TXFORMAT log2 width/height
       (also avoids Catalyst 6.2 leaving stale NON_POWER2 set on mipmapped POT
       textures after binding an NPOT RT on the same unit). */
    int      has_mip = (max_mip > 0u && minf >= 2u && minf != 8u && minf != 9u);
    int      npot    = !!(txfmt & RADEON_TXFORMAT_NON_POWER2) && !is_cube && !has_mip;
    uint32_t w, h, pitch, num_mips;

    if (npot) {
        w        = (txsize & 0x7ffu) + 1u;
        h        = ((txsize >> 16) & 0x7ffu) + 1u;
        pitch    = (txpitch & 0x3fe0u) + 32u;
        num_mips = 1u;
    } else {
        uint32_t lw = (txfmt >> RADEON_TXFORMAT_WIDTH_SHIFT) & 15u;
        uint32_t lh = (txfmt >> RADEON_TXFORMAT_HEIGHT_SHIFT) & 15u;
        if (lw > 11u) lw = 11u;
        if (lh > 11u) lh = 11u;
        w        = 1u << lw;
        h        = 1u << lh;
        if (is_cube)
            h = w;
        pitch    = 0u;
        if (minf >= 2u && minf != 8u && minf != 9u) {
            num_mips     = max_mip + 1u;
            uint32_t lim = 1u;
            uint32_t tw = w, th = h;
            while (tw > 1u || th > 1u) {
                tw = (tw > 1u) ? (tw >> 1) : 1u;
                th = (th > 1u) ? (th >> 1) : 1u;
                lim++;
            }
            if (num_mips > lim)
                num_mips = lim;
        } else {
            num_mips = 1u;
        }
    }

    if (w > 2048u) w = 2048u;
    if (h > 2048u) h = 2048u;
    *out_w     = w;
    *out_h     = h;
    *out_img_w = w;
    *out_img_h = h;
    *out_mips  = num_mips;

    if (!mc_addr)
        return is_cube ? vk->dummy_cube_view : vk->dummy_view;

    int      is_vram   = radeon_mc_is_vram(dev, mc_addr);
    uint32_t tile_mode = (!is_vram && !npot)
        ? (raw_off & (RADEON_TXO_MACRO_TILE | RADEON_TXO_MICRO_TILE))
        : 0u;

    /* Ultra-fast 2D VRAM static-texture hash hit path: when mc_addr cannot
       overlap any live/dirty RT, active batch RT, inflight readback, or direct_fb
       (99%+ of game textures), skip rvk_save_cur_rt(), RT scans, mip span loop,
       and (when tex_gen matches) vram_block_gen scan completely! */
    if (!is_cube && is_vram) {
        uint32_t bucket   = ((mc_addr >> 5) * 2654435761u) & (RVK_TEX_HASH_SIZE - 1u);
#if defined(__GNUC__) || defined(__clang__)
        __builtin_prefetch(&vk->tex_hash[bucket], 0, 1);
#endif
        uint32_t voff     = radeon_mc_to_vram(dev, mc_addr);
        uint32_t b2mb     = voff >> 21;
        uint64_t t_2mb    = (b2mb < 64u) ? (1ull << b2mb) : ~0ull;
        int      maybe_rt = ((radeon_vk_live_rt_2mb_mask | radeon_vk_dirty_rt_2mb_mask) & t_2mb) != 0u;
        if (!maybe_rt && vk->num_draws > 0u && vk->batch_color_offset) {
            uint32_t col_sz = (vk->batch_color_pitch >= vk->rt_w ? vk->batch_color_pitch : vk->rt_w) * 4u * vk->rt_h;
            if (mc_addr >= vk->batch_color_offset && mc_addr < vk->batch_color_offset + col_sz)
                maybe_rt = 1;
        }
        if (!maybe_rt && vk->cur_rt_idx >= 0 && vk->vram_dirty && vk->gpu_color_valid && vk->gpu_color_off) {
            uint32_t col_sz = (vk->gpu_color_pitch >= vk->rt_w ? vk->gpu_color_pitch : vk->rt_w) * 4u * vk->rt_h;
            if (mc_addr >= vk->gpu_color_off && mc_addr < vk->gpu_color_off + col_sz)
                maybe_rt = 1;
        }
        if (!maybe_rt && vk->inflight && vk->inflight_has_rb) {
            uint32_t col_sz = (vk->inflight_rb_pitch >= vk->inflight_rb_w ? vk->inflight_rb_pitch : vk->inflight_rb_w) * 4u * vk->inflight_rb_h;
            if (mc_addr >= vk->inflight_rb_mc && mc_addr < vk->inflight_rb_mc + col_sz)
                maybe_rt = 1;
        }
        if (!maybe_rt) {
            for (int df = 0; df < 2; df++) {
                if (dev->r3d.direct_fb[df].valid
                    && mc_addr >= dev->r3d.direct_fb[df].mc
                    && mc_addr < dev->r3d.direct_fb[df].mc + dev->r3d.direct_fb[df].size) {
                    maybe_rt = 1;
                    break;
                }
            }
        }
        if (!maybe_rt) {
            for (uint32_t p = 0; p < RVK_TEX_HASH_SIZE; p++) {
                uint32_t hidx = (bucket + p) & (RVK_TEX_HASH_SIZE - 1u);
                int16_t  slot = vk->tex_hash[hidx].slot;
                if (slot < 0)
                    break;
                if (vk->tex_hash[hidx].mc_addr != mc_addr)
                    continue;
                rvk_tex_entry_t *e = &vk->tex_cache[slot];
                if (e->used && !e->is_cube && e->mc_addr == mc_addr && e->fmt == fmt
                    && e->w == w && e->h == h && e->pitch == pitch
                    && e->num_mips == num_mips && e->tile_mode == tile_mode) {
                    uint64_t bgen = e->verified_block_gen;
                    int      ok   = (e->verified_tex_gen == dev->r3d.tex_gen);
                    if (!ok && e->span_sz > 0u) {
                        bgen = rvk_vram_blocks_gen(dev, mc_addr, e->span_sz);
                        if (bgen == e->verified_block_gen) {
                            e->verified_tex_gen = dev->r3d.tex_gen;
                            ok                  = 1;
                        }
                    }
                    if (ok) {
                        e->last_used               = ++vk->tex_lru_tick;
                        e->last_batch_id           = vk->batch_id;
                        vk->last_tex_valid[unit]   = 1;
                        vk->last_tex_is_vram[unit] = 1;
                        vk->last_tex_is_cube[unit] = 0;
                        vk->last_tex_off[unit]     = raw_off;
                        vk->last_tex_fmt[unit]     = txfmt;
                        vk->last_tex_filt[unit]    = txfilt;
                        vk->last_tex_size[unit]    = txsize;
                        vk->last_tex_pitch[unit]   = txpitch;
                        vk->last_tex_mc[unit]      = mc_addr;
                        vk->last_tex_span[unit]    = e->span_sz;
                        vk->last_tex_bgen[unit]    = bgen;
                        vk->last_tex_view[unit]    = e->view;
                        vk->last_tex_w[unit]       = w;
                        vk->last_tex_h[unit]       = h;
                        vk->last_tex_mips[unit]    = num_mips;
                        vk->last_tex_gen[unit]     = dev->r3d.tex_gen;
                        vk->last_tex_cp_gen[unit]  = dev->r3d.cp_drain_gen;
                        return e->view;
                    }
                    break;
                }
            }
        }
    }

    uint32_t faces[6];
    faces[0] = mc_addr;
    uint64_t cube_2mb_mask = 0u;
    int      cube_non_vram = 0;
    if (is_cube) {
        for (int f = 0; f < 5; f++)
            faces[f + 1] = dev->r200.tex[unit].cubic_offset[f] & RADEON_TXO_OFFSET_MASK;
        for (int f = 0; f < 6; f++) {
            if (faces[f] && radeon_mc_is_vram(dev, faces[f])) {
                uint32_t b2 = radeon_mc_to_vram(dev, faces[f]) >> 21;
                cube_2mb_mask |= (b2 < 64u) ? (1ull << b2) : ~0ull;
            } else if (faces[f]) {
                cube_non_vram = 1;
            }
        }
    } else {
        for (int f = 0; f < 5; f++)
            faces[f + 1] = 0u;
    }

    /* Render-to-texture coherency: flush active batch if sampling it, then check
       zero-readback GPU RTT fast paths BEFORE forcing any VRAM readback/fence stall. */
    if (vk->num_draws > 0u && vk->batch_color_offset) {
        uint32_t col_sz  = (vk->batch_color_pitch >= vk->rt_w ? vk->batch_color_pitch : vk->rt_w) * 4u * vk->rt_h;
        int      hit_cur = (mc_addr >= vk->batch_color_offset && mc_addr < vk->batch_color_offset + col_sz);
        if (!hit_cur && is_cube) {
            for (int f = 1; f < 6; f++) {
                if (faces[f] >= vk->batch_color_offset && faces[f] < vk->batch_color_offset + col_sz) {
                    hit_cur = 1;
                    break;
                }
            }
        }
        if (hit_cur)
            radeon_vk_flush(dev);
    }
    rvk_save_cur_rt(vk);

    /* Zero-readback GPU cubemap RTT fast path: copy live RT slot color images directly into
       a GPU cubemap VkImage via vkCmdCopyImage (eliminates 6x VRAM readbacks + fence stalls).
       Fast-rejected by 2 MB live-RT bitmask + rt_live_mask[] (avoids 6x128 scan on normal cubemaps). */
    if (is_cube && num_mips == 1u
        && (cube_non_vram || (cube_2mb_mask & radeon_vk_live_rt_2mb_mask) != 0u)
        && (fmt == RADEON_TXFORMAT_ARGB8888 || fmt == RADEON_TXFORMAT_RGB565
            || fmt == RADEON_TXFORMAT_ARGB1555 || fmt == RADEON_TXFORMAT_ARGB4444)) {
        int face_slot[6] = { -1, -1, -1, -1, -1, -1 };
        int matched_any  = 0;
        int blocked_fc   = 0;
        for (int f = 0; f < 6; f++) {
            int found_f = 0;
            for (uint32_t widx = 0; widx < 2u && !found_f; widx++) {
                uint64_t lm = vk->rt_live_mask[widx];
                while (lm) {
                    uint32_t       bit = (uint32_t) __builtin_ctzll(lm);
                    lm                &= lm - 1ull;
                    uint32_t       i   = (widx << 6) | bit;
                    rvk_rt_slot_t *s   = &vk->rt_slots[i];
                    if (!s->gpu_color_valid || !s->gpu_color_off || s->color_img == VK_NULL_HANDLE)
                        continue;
                    if (s->gpu_color_off == faces[f] && s->w == w && s->h == h && (int) i != vk->cur_rt_idx
                        && ((s->gpu_color_fmt == RADEON_COLOR_FORMAT_ARGB8888 && fmt == RADEON_TXFORMAT_ARGB8888)
                            || (s->gpu_color_fmt == RADEON_COLOR_FORMAT_RGB565 && fmt == RADEON_TXFORMAT_RGB565)
                            || (s->gpu_color_fmt == RADEON_COLOR_FORMAT_ARGB1555 && fmt == RADEON_TXFORMAT_ARGB1555)
                            || (s->gpu_color_fmt == RADEON_COLOR_FORMAT_ARGB4444 && fmt == RADEON_TXFORMAT_ARGB4444))) {
                        if (s->pending_fc) {
                            blocked_fc = 1;
                        } else {
                            face_slot[f] = (int) i;
                            matched_any  = 1;
                        }
                        found_f = 1;
                        break;
                    }
                }
            }
        }
        if (matched_any && !blocked_fc) {
            int      cidx     = -1;
            int      free_c   = -1;
            int      lru_c    = 0;
            uint64_t best_lru = UINT64_MAX;
            for (uint32_t ci = 0; ci < RVK_MAX_GPU_CUBES; ci++) {
                rvk_gpu_cube_t *c = &vk->gpu_cubes[ci];
                if (!c->used) {
                    if (free_c < 0)
                        free_c = (int) ci;
                    continue;
                }
                if (c->w == w && c->h == h && c->fmt == fmt) {
                    cidx = (int) ci;
                    break;
                }
                if (c->last_used < best_lru) {
                    best_lru = c->last_used;
                    lru_c    = (int) ci;
                }
            }
            if (cidx < 0) {
                cidx              = (free_c >= 0) ? free_c : lru_c;
                rvk_gpu_cube_t *c = &vk->gpu_cubes[cidx];
                if (c->used) {
                    if (vk->inflight)
                        rvk_finish_inflight(dev);
                    if (vk->num_draws > 0u || vk->num_tex_uploads > 0u || vk->cmd_recording)
                        radeon_vk_flush_ex(dev, 0, 1, 0);
                    rvk_worker_wait_idle(vk);
                    rvk_destroy_gpu_cube(vk, c);
                }
                VkImageCreateInfo ici = { 0 };
                ici.sType             = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
                ici.flags             = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
                ici.imageType         = VK_IMAGE_TYPE_2D;
                ici.format            = VK_FORMAT_B8G8R8A8_UNORM;
                ici.extent.width      = w;
                ici.extent.height     = h;
                ici.extent.depth      = 1;
                ici.mipLevels         = 1;
                ici.arrayLayers       = 6;
                ici.samples           = VK_SAMPLE_COUNT_1_BIT;
                ici.tiling            = VK_IMAGE_TILING_OPTIMAL;
                ici.usage             = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
                ici.sharingMode       = VK_SHARING_MODE_EXCLUSIVE;
                ici.initialLayout     = VK_IMAGE_LAYOUT_UNDEFINED;
                if (vk->vkCreateImage(vk->device, &ici, NULL, &c->img) == VK_SUCCESS) {
                    VkMemoryRequirements mr;
                    vk->vkGetImageMemoryRequirements(vk->device, c->img, &mr);
                    uint32_t mt = rvk_find_mem_type(vk, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                    if (mt == UINT32_MAX)
                        mt = rvk_find_mem_type(vk, mr.memoryTypeBits, 0);
                    VkMemoryAllocateInfo mai = { 0 };
                    mai.sType                = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                    mai.allocationSize       = mr.size;
                    mai.memoryTypeIndex      = mt;
                    if (vk->vkAllocateMemory(vk->device, &mai, NULL, &c->mem) == VK_SUCCESS) {
                        vk->vkBindImageMemory(vk->device, c->img, c->mem, 0);
                        VkImageViewCreateInfo ivci           = { 0 };
                        ivci.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                        ivci.image                           = c->img;
                        ivci.viewType                        = VK_IMAGE_VIEW_TYPE_CUBE;
                        ivci.format                          = VK_FORMAT_B8G8R8A8_UNORM;
                        ivci.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
                        ivci.subresourceRange.baseMipLevel   = 0;
                        ivci.subresourceRange.levelCount     = 1;
                        ivci.subresourceRange.baseArrayLayer = 0;
                        ivci.subresourceRange.layerCount     = 6;
                        if (vk->vkCreateImageView(vk->device, &ivci, NULL, &c->view) == VK_SUCCESS) {
                            c->used = 1;
                            c->w    = w;
                            c->h    = h;
                            c->fmt  = fmt;
                        }
                    }
                }
                if (!c->used)
                    rvk_destroy_gpu_cube(vk, c);
            }

            rvk_gpu_cube_t *c = &vk->gpu_cubes[cidx];
            if (c->used) {
                c->last_used        = ++vk->rt_lru_tick;
                uint32_t face_bytes = rvk_align_up(w * h * 4u, 16u);
                if (vk->num_tex_uploads + 6u > RVK_MAX_TEX_UPLOADS)
                    radeon_vk_flush_ex(dev, 0, 0, 0);
                for (int f = 0; f < 6; f++) {
                    if (face_slot[f] >= 0) {
                        rvk_rt_slot_t *s = &vk->rt_slots[face_slot[f]];
                        s->last_used     = ++vk->rt_lru_tick;
                        if (!c->face_inited[f] || c->face_mc[f] != faces[f] || c->face_gen[f] != s->render_gen) {
                            rvk_tex_upload_t *up = &vk->tex_uploads[vk->num_tex_uploads++];
                            up->image            = c->img;
                            up->src_img          = s->color_img;
                            up->w                = w;
                            up->h                = h;
                            up->src_x            = 0;
                            up->src_y            = 0;
                            up->dst_x            = 0;
                            up->dst_y            = 0;
                            up->mip_level        = 0u;
                            up->array_layer      = (uint32_t) f;
                            up->staging_offset   = 0u;
                            up->preserve_dst     = 0u;
                            c->face_inited[f]    = 1;
                            c->face_mc[f]        = faces[f];
                            c->face_gen[f]       = s->render_gen;
                            c->face_bgen[f]      = 0u;
                        }
                    } else {
                        uint32_t fcpp  = rvk_tex_src_cpp(fmt);
                        uint32_t frow  = pitch ? pitch : rvk_align_up(w * fcpp, 16u);
                        uint64_t fbgen = (faces[f] && radeon_mc_is_vram(dev, faces[f]))
                            ? rvk_vram_blocks_gen(dev, faces[f], frow * h)
                            : 0u;
                        if (!c->face_inited[f] || c->face_mc[f] != faces[f] || c->face_gen[f] != 0u || c->face_bgen[f] != fbgen) {
                            if (vk->tex_staging_used + face_bytes > vk->tex_staging_limit)
                                radeon_vk_flush_ex(dev, 0, 1, 1);
                            uint32_t  stg_off = rvk_align_up(vk->tex_staging_used, 16u);
                            uint32_t *dst     = (uint32_t *) ((uint8_t *) vk->tex_staging.mapped + stg_off);
                            vk->tex_staging_used = stg_off + face_bytes;
                            uint32_t src_bytes = frow * h;
                            if (faces[f] && radeon_mc_is_vram(dev, faces[f])) {
                                uint32_t voff = radeon_mc_to_vram(dev, faces[f]);
                                if (voff + src_bytes <= dev->vram_size) {
                                    const uint8_t *vsrc = &dev->svga.vram[voff];
                                    for (uint32_t y = 0; y < h; y++)
                                        rvk_decode_tex_row(fmt, vsrc + y * frow, dst + y * w, w);
                                } else {
                                    memset(dst, 0, w * h * 4u);
                                }
                            } else if (faces[f]) {
                                uint8_t *sbuf = (uint8_t *) malloc(src_bytes);
                                if (sbuf) {
                                    radeon_mc_read_bytes(dev, faces[f], sbuf, src_bytes);
                                    for (uint32_t y = 0; y < h; y++)
                                        rvk_decode_tex_row(fmt, sbuf + y * frow, dst + y * w, w);
                                    free(sbuf);
                                } else {
                                    memset(dst, 0, w * h * 4u);
                                }
                            } else {
                                memset(dst, 0, w * h * 4u);
                            }
                            rvk_tex_upload_t *up = &vk->tex_uploads[vk->num_tex_uploads++];
                            up->image            = c->img;
                            up->src_img          = VK_NULL_HANDLE;
                            up->w                = w;
                            up->h                = h;
                            up->src_x            = 0;
                            up->src_y            = 0;
                            up->dst_x            = 0;
                            up->dst_y            = 0;
                            up->mip_level        = 0u;
                            up->array_layer      = (uint32_t) f;
                            up->staging_offset   = stg_off;
                            up->preserve_dst     = 0u;
                            c->face_inited[f]    = 1;
                            c->face_mc[f]        = faces[f];
                            c->face_gen[f]       = 0u;
                            c->face_bgen[f]      = fbgen;
                        }
                    }
                }
                return c->view;
            }
        }
    }

    if (!is_cube && (vk->rt_exact_bloom & (1ull << ((mc_addr >> 12) & 63u))) != 0u) {
        for (uint32_t widx = 0; widx < 2u; widx++) {
            uint64_t lm = vk->rt_live_mask[widx];
            while (lm) {
                uint32_t bit = (uint32_t) __builtin_ctzll(lm);
                lm &= lm - 1u;
                uint32_t       i = (widx << 6) | bit;
                rvk_rt_slot_t *s = &vk->rt_slots[i];
                if (!s->gpu_color_valid || !s->gpu_color_off || s->color_view == VK_NULL_HANDLE)
                    continue;
                int is_abgr8888 = (s->gpu_color_fmt == RADEON_COLOR_FORMAT_ARGB8888 && fmt == R200_TXFORMAT_ABGR8888);
                if (!s->pending_fc && s->gpu_color_off == mc_addr && num_mips == 1u
                    && ((s->w == w && s->h == h)
                        || (npot && s->w >= w && s->h >= h
                            && (s->w - w) <= 64u && (s->h - h) <= 64u
                            && (pitch == 0u || pitch == s->gpu_color_pitch * rvk_color_cpp(s->gpu_color_fmt))))
                    && (int) i != vk->cur_rt_idx
                    && ((s->gpu_color_fmt == RADEON_COLOR_FORMAT_ARGB8888 && fmt == RADEON_TXFORMAT_ARGB8888)
                        || is_abgr8888
                        || (s->gpu_color_fmt == RADEON_COLOR_FORMAT_RGB565 && fmt == RADEON_TXFORMAT_RGB565)
                        || (s->gpu_color_fmt == RADEON_COLOR_FORMAT_ARGB1555 && fmt == RADEON_TXFORMAT_ARGB1555)
                        || (s->gpu_color_fmt == RADEON_COLOR_FORMAT_ARGB4444 && fmt == RADEON_TXFORMAT_ARGB4444))) {
                    VkImageView rtt_view = s->color_view;
                    if (is_abgr8888) {
                        if (s->color_view_abgr == VK_NULL_HANDLE) {
                            VkImageViewCreateInfo ivci           = { 0 };
                            ivci.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                            ivci.image                           = s->color_img;
                            ivci.viewType                        = VK_IMAGE_VIEW_TYPE_2D;
                            ivci.format                          = VK_FORMAT_B8G8R8A8_UNORM;
                            ivci.components.r                    = VK_COMPONENT_SWIZZLE_B;
                            ivci.components.g                    = VK_COMPONENT_SWIZZLE_G;
                            ivci.components.b                    = VK_COMPONENT_SWIZZLE_R;
                            ivci.components.a                    = VK_COMPONENT_SWIZZLE_A;
                            ivci.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
                            ivci.subresourceRange.baseMipLevel   = 0;
                            ivci.subresourceRange.levelCount     = 1;
                            ivci.subresourceRange.baseArrayLayer = 0;
                            ivci.subresourceRange.layerCount     = 1;
                            if (vk->vkCreateImageView(vk->device, &ivci, NULL, &s->color_view_abgr) != VK_SUCCESS)
                                s->color_view_abgr = VK_NULL_HANDLE;
                        }
                        rtt_view = s->color_view_abgr;
                    }
                    if (rtt_view != VK_NULL_HANDLE) {
                        s->last_used = ++vk->rt_lru_tick;
                        *out_w       = w;
                        *out_h       = h;
                        *out_img_w   = s->w;
                        *out_img_h   = s->h;
                        return rtt_view;
                    }
                }
            }
        }
    }
    if (vk->inflight && vk->inflight_has_rb) {
        uint32_t col_sz = (vk->inflight_rb_pitch >= vk->inflight_rb_w ? vk->inflight_rb_pitch : vk->inflight_rb_w) * 4u * vk->inflight_rb_h;
        if (mc_addr >= vk->inflight_rb_mc && mc_addr < vk->inflight_rb_mc + col_sz)
            rvk_finish_inflight(dev);
    }
    if (vk->cur_rt_idx >= 0 && vk->vram_dirty && vk->gpu_color_valid && vk->gpu_color_off)
        rvk_save_cur_rt(vk);
    for (uint32_t widx = 0; widx < 2u; widx++) {
        uint64_t dm = vk->rt_dirty_mask[widx];
        while (dm) {
            uint32_t       bit = (uint32_t) __builtin_ctzll(dm);
            dm                &= dm - 1ull;
            uint32_t       i   = (widx << 6) | bit;
            rvk_rt_slot_t *s   = &vk->rt_slots[i];
            if (!s->gpu_color_valid || !s->gpu_color_off || !s->vram_dirty) {
                vk->rt_dirty_mask[widx] &= ~(1ull << bit);
                continue;
            }
            uint32_t col_sz = (s->gpu_color_pitch >= s->w ? s->gpu_color_pitch : s->w) * 4u * s->h;
            int      hit    = (mc_addr >= s->gpu_color_off && mc_addr < s->gpu_color_off + col_sz);
            if (!hit && is_cube) {
                for (int f = 1; f < 6; f++) {
                    if (faces[f] >= s->gpu_color_off && faces[f] < s->gpu_color_off + col_sz) {
                        hit = 1;
                        break;
                    }
                }
            }
            if (hit) {
                int mat = 0;
                for (int df = 0; df < 2; df++) {
                    if (dev->r3d.direct_fb[df].valid && dev->r3d.direct_fb[df].mc == s->gpu_color_off
                        && vk->dfb_render_gen[df] == s->render_gen) {
                        radeon_vk_materialize_direct_fb_slot(dev, df);
                        mat = 1;
                        break;
                    }
                }
                if (!mat) {
                    for (int df = 0; df < 2; df++) {
                        if (dev->r3d.direct_fb[df].valid && dev->r3d.direct_fb[df].mc == s->gpu_color_off) {
                            if (dev->scan_busy && dev->scan_dfb_slot == df) {
                                radeon_display_scanout_wait(dev);
                                dev->scan_frame_active = 0;
                            }
                            dev->r3d.direct_fb[df].valid = 0;
                            vk->dfb_render_gen[df]       = 0u;
                        }
                    }
                    rvk_sync_slot_vram(dev, (int) i);
                }
            }
        }
    }
    for (int s = 0; s < 2; s++) {
        if (dev->r3d.direct_fb[s].valid
            && mc_addr >= dev->r3d.direct_fb[s].mc
            && mc_addr < dev->r3d.direct_fb[s].mc + dev->r3d.direct_fb[s].size)
            radeon_vk_materialize_direct_fb_slot(dev, s);
    }

    int      is_dxt    = (fmt == RADEON_TXFORMAT_DXT1 || fmt == RADEON_TXFORMAT_DXT23 || fmt == RADEON_TXFORMAT_DXT45);
    int      is_snorm  = (fmt == R200_TXFORMAT_DVDU88 || fmt == R200_TXFORMAT_LDVDU655 || fmt == R200_TXFORMAT_LDVDU8888);
    uint32_t block_sz  = (fmt == RADEON_TXFORMAT_DXT1) ? 8u : 16u;
    uint32_t cpp       = rvk_tex_src_cpp(fmt);
    uint32_t level0_sz = is_dxt
        ? (rvk_align_up(((w + 3u) / 4u) * block_sz, 16u) * ((h + 3u) / 4u))
        : ((pitch ? pitch : rvk_align_up(w * cpp, 16u)) * h);
    uint32_t span_sz   = level0_sz;
    if (num_mips > 1u) {
        span_sz = 0u;
        for (uint32_t m = 0; m < num_mips; m++) {
            uint32_t mw = (w >> m) ? (w >> m) : 1u;
            uint32_t mh = (h >> m) ? (h >> m) : 1u;
            if (is_dxt) {
                uint32_t wb      = (mw + 3u) / 4u;
                uint32_t hb      = (mh + 3u) / 4u;
                uint32_t src_row = rvk_align_up(wb * block_sz, 16u);
                span_sz += src_row * ((hb < 2u) ? 2u : hb);
            } else {
                uint32_t row_bytes = (m == 0 && pitch) ? pitch : rvk_align_up(mw * cpp, 16u);
                span_sz += row_bytes * ((mh < 2u) ? 2u : mh);
            }
        }
    }

    uint32_t num_faces = is_cube ? 6u : 1u;

    uint64_t cur_block_gen = 0u;
    if (is_vram) {
        for (uint32_t f = 0; f < num_faces; f++) {
            if (faces[f] && radeon_mc_is_vram(dev, faces[f]))
                cur_block_gen += rvk_vram_blocks_gen(dev, faces[f], span_sz);
        }
    }
    uint64_t hash      = 0u;
    int      have_hash = 0;

    int      reuse_slot = -1;
    uint32_t bucket     = ((mc_addr >> 5) * 2654435761u) & (RVK_TEX_HASH_SIZE - 1u);
    for (uint32_t p = 0; p < RVK_TEX_HASH_SIZE; p++) {
        uint32_t hidx = (bucket + p) & (RVK_TEX_HASH_SIZE - 1u);
        int16_t  slot = vk->tex_hash[hidx].slot;
        if (slot < 0)
            break;
        if (vk->tex_hash[hidx].mc_addr != mc_addr)
            continue;
        rvk_tex_entry_t *e = &vk->tex_cache[slot];
        if (e->used && e->is_cube == is_cube && e->mc_addr == mc_addr && e->fmt == fmt
            && e->w == w && e->h == h && e->pitch == pitch
            && e->num_mips == num_mips && e->tile_mode == tile_mode
            && (!is_cube || memcmp(e->cubic_offset, &faces[1], 5 * sizeof(uint32_t)) == 0)) {
            if ((is_vram && e->verified_block_gen == cur_block_gen)
                || (!is_vram && dev->r3d.cp_drain_gen != 0u && e->verified_cp_gen == dev->r3d.cp_drain_gen)) {
                e->span_sz                 = span_sz;
                e->verified_tex_gen        = dev->r3d.tex_gen;
                e->last_used               = ++vk->tex_lru_tick;
                e->last_batch_id           = vk->batch_id;
                vk->last_tex_valid[unit]   = 1;
                vk->last_tex_is_vram[unit] = (uint8_t) is_vram;
                vk->last_tex_is_cube[unit] = (uint8_t) is_cube;
                vk->last_tex_off[unit]     = raw_off;
                vk->last_tex_fmt[unit]     = txfmt;
                vk->last_tex_filt[unit]    = txfilt;
                vk->last_tex_size[unit]    = txsize;
                vk->last_tex_pitch[unit]   = txpitch;
                vk->last_tex_mc[unit]      = mc_addr;
                vk->last_tex_span[unit]    = span_sz;
                vk->last_tex_bgen[unit]    = cur_block_gen;
                vk->last_tex_view[unit]    = e->view;
                vk->last_tex_w[unit]       = w;
                vk->last_tex_h[unit]       = h;
                vk->last_tex_mips[unit]    = num_mips;
                vk->last_tex_gen[unit]     = dev->r3d.tex_gen;
                vk->last_tex_cp_gen[unit]  = dev->r3d.cp_drain_gen;
                if (is_cube)
                    memcpy(vk->last_tex_cubic_off[unit], dev->r200.tex[unit].cubic_offset, 5 * sizeof(uint32_t));
                return e->view;
            }
            if (!have_hash) {
                hash = rvk_hash_tex_sample(dev, mc_addr, level0_sz);
                if (is_cube) {
                    for (int f = 1; f < 6; f++)
                        if (faces[f])
                            hash ^= rvk_hash_tex_sample(dev, faces[f], level0_sz) * (uint64_t) (f * 2654435761u + 1u);
                }
                have_hash = 1;
            }
            if (e->hash == hash) {
                e->span_sz            = span_sz;
                e->verified_block_gen = cur_block_gen;
                e->verified_cp_gen    = dev->r3d.cp_drain_gen;
                e->verified_tex_gen   = dev->r3d.tex_gen;
                e->last_used          = ++vk->tex_lru_tick;
                e->last_batch_id      = vk->batch_id;
                vk->last_tex_valid[unit]   = 1;
                vk->last_tex_is_vram[unit] = (uint8_t) is_vram;
                vk->last_tex_is_cube[unit] = (uint8_t) is_cube;
                vk->last_tex_off[unit]     = raw_off;
                vk->last_tex_fmt[unit]     = txfmt;
                vk->last_tex_filt[unit]    = txfilt;
                vk->last_tex_size[unit]    = txsize;
                vk->last_tex_pitch[unit]   = txpitch;
                vk->last_tex_mc[unit]      = mc_addr;
                vk->last_tex_span[unit]    = span_sz;
                vk->last_tex_bgen[unit]    = cur_block_gen;
                vk->last_tex_view[unit]    = e->view;
                vk->last_tex_w[unit]       = w;
                vk->last_tex_h[unit]       = h;
                vk->last_tex_mips[unit]    = num_mips;
                vk->last_tex_gen[unit]     = dev->r3d.tex_gen;
                vk->last_tex_cp_gen[unit]  = dev->r3d.cp_drain_gen;
                if (is_cube)
                    memcpy(vk->last_tex_cubic_off[unit], dev->r200.tex[unit].cubic_offset, 5 * sizeof(uint32_t));
                return e->view;
            }
            reuse_slot = (int) slot;
            break;
        }
    }
    if (!have_hash) {
        hash = rvk_hash_tex_sample(dev, mc_addr, level0_sz);
        if (is_cube) {
            for (int f = 1; f < 6; f++)
                if (faces[f])
                    hash ^= rvk_hash_tex_sample(dev, faces[f], level0_sz) * (uint64_t) (f * 2654435761u + 1u);
        }
    }

    uint32_t per_face_bytes = 0u;
    for (uint32_t m = 0; m < num_mips; m++) {
        uint32_t mw = (w >> m) ? (w >> m) : 1u;
        uint32_t mh = (h >> m) ? (h >> m) : 1u;
        if (is_dxt && vk->bc_supported)
            per_face_bytes += rvk_align_up(((mw + 3u) / 4u) * ((mh + 3u) / 4u) * block_sz, 16u);
        else
            per_face_bytes += rvk_align_up(mw * mh * 4u, 16u);
    }
    uint32_t total_upload_bytes = per_face_bytes * num_faces;
    uint32_t total_uploads      = num_mips * num_faces;

    if (vk->tex_staging_used + total_upload_bytes > vk->tex_staging_limit)
        radeon_vk_flush_ex(dev, 0, 1, 1);
    else if (vk->num_tex_uploads + total_uploads > RVK_MAX_TEX_UPLOADS)
        radeon_vk_flush_ex(dev, 0, 0, 0);
    if (total_upload_bytes > (vk->tex_staging.size >> 1))
        return is_cube ? vk->dummy_cube_view : vk->dummy_view;

    VkFormat vk_fmt = is_snorm ? VK_FORMAT_R8G8B8A8_SNORM : VK_FORMAT_B8G8R8A8_UNORM;
    if (is_dxt && vk->bc_supported) {
        if (fmt == RADEON_TXFORMAT_DXT1)
            vk_fmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        else if (fmt == RADEON_TXFORMAT_DXT23)
            vk_fmt = VK_FORMAT_BC2_UNORM_BLOCK;
        else
            vk_fmt = VK_FORMAT_BC3_UNORM_BLOCK;
    }

    rvk_tex_entry_t *e        = NULL;
    int              new_slot = -1;
    if (reuse_slot >= 0) {
        e = &vk->tex_cache[reuse_slot];
        rvk_prepare_tex_reuse(dev, vk, e);
    } else {
        int      slot     = -1;
        uint64_t best_lru = UINT64_MAX;
        for (uint32_t i = 0; i < RVK_MAX_TEX_CACHE; i++) {
            if (!vk->tex_cache[i].used) {
                slot = (int) i;
                break;
            }
            if (vk->tex_cache[i].last_used < best_lru) {
                best_lru = vk->tex_cache[i].last_used;
                slot     = (int) i;
            }
        }
        if (vk->tex_cache[slot].used) {
            rvk_tex_entry_t *ev          = &vk->tex_cache[slot];
            int              ev_inflight = (vk->inflight
                                            && (ev->last_batch_id == vk->inflight_batch_id
                                                || (ev->alt_image && ev->alt_batch_id == vk->inflight_batch_id)));
            int              ev_current  = ((vk->num_draws > 0u || vk->num_tex_uploads > 0u || vk->cmd_recording)
                                            && (ev->last_batch_id == vk->batch_id
                                                || (ev->alt_image && ev->alt_batch_id == vk->batch_id)));
            if (ev_inflight)
                rvk_finish_inflight(dev);
            if (ev_current)
                radeon_vk_flush_ex(dev, 0, 1, 0);
            rvk_worker_wait_idle(vk);
            rvk_free_tex_entry(vk, ev);
            rvk_tex_hash_rebuild(vk);
        }
        new_slot = slot;

        e = &vk->tex_cache[slot];
        if (!rvk_alloc_tex_image(vk, w, h, num_mips, is_cube, vk_fmt, &e->image, &e->mem, &e->view))
            return is_cube ? vk->dummy_cube_view : vk->dummy_view;
    }

    uint64_t t_tex0 = radeon_do_log ? rvk_now_us() : 0u;
    uint8_t  row_tmp[8192];

    for (uint32_t f = 0; f < num_faces; f++) {
        uint32_t src_addr = faces[f] ? faces[f] : mc_addr;
        for (uint32_t m = 0; m < num_mips; m++) {
            uint32_t mw          = (w >> m) ? (w >> m) : 1u;
            uint32_t mh          = (h >> m) ? (h >> m) : 1u;
            uint32_t stg_off     = rvk_align_up(vk->tex_staging_used, 16u);
            uint8_t *dst         = (uint8_t *) vk->tex_staging.mapped + stg_off;
            int      src_is_vram = radeon_mc_is_vram(dev, src_addr);
            uint32_t vram_off    = src_is_vram ? radeon_mc_to_vram(dev, src_addr) : 0u;

            if (is_dxt && vk->bc_supported) {
                uint32_t wb      = (mw + 3u) / 4u;
                uint32_t hb      = (mh + 3u) / 4u;
                uint32_t dst_row = wb * block_sz;
                uint32_t src_row = rvk_align_up(dst_row, 16u);
                uint32_t hb_pad  = (hb < 2u) ? 2u : hb;
                if (src_is_vram && vram_off + src_row * hb <= dev->vram_size) {
                    if (src_row == dst_row)
                        memcpy(dst, &dev->svga.vram[vram_off], dst_row * hb);
                    else
                        for (uint32_t by = 0; by < hb; by++)
                            memcpy(dst + by * dst_row, &dev->svga.vram[vram_off + by * src_row], dst_row);
                } else if (!src_is_vram && tile_mode != 0u) {
                    uint32_t mip_bytes = src_row * hb_pad;
                    uint8_t *tbuf      = (uint8_t *) malloc(mip_bytes);
                    if (tbuf) {
                        radeon_mc_read_bytes(dev, src_addr, tbuf, mip_bytes);
                        int macro_on = !!(tile_mode & RADEON_TXO_MACRO_TILE);
                        int micro_on = !!(tile_mode & RADEON_TXO_MICRO_TILE);
                        if (src_row == dst_row) {
                            rvk_detile_r100_mip(tbuf, dst, src_row, hb, macro_on, micro_on);
                        } else {
                            uint8_t *lbuf = (uint8_t *) malloc(mip_bytes);
                            if (lbuf) {
                                rvk_detile_r100_mip(tbuf, lbuf, src_row, hb, macro_on, micro_on);
                                for (uint32_t by = 0; by < hb; by++)
                                    memcpy(dst + by * dst_row, lbuf + by * src_row, dst_row);
                                free(lbuf);
                            }
                        }
                        free(tbuf);
                    }
                } else {
                    for (uint32_t by = 0; by < hb; by++)
                        radeon_mc_read_bytes(dev, src_addr + by * src_row, dst + by * dst_row, dst_row);
                }
                src_addr += src_row * hb_pad;
                vk->tex_staging_used = stg_off + dst_row * hb;
            } else {
                uint32_t row_bytes = (m == 0 && pitch) ? pitch : rvk_align_up(mw * cpp, 16u);
                uint32_t mh_pad    = (mh < 2u) ? 2u : mh;
                if (src_is_vram && vram_off + row_bytes * mh <= dev->vram_size) {
                    const uint8_t *vsrc = &dev->svga.vram[vram_off];
                    for (uint32_t y = 0; y < mh; y++)
                        rvk_decode_tex_row(fmt, vsrc + y * row_bytes, (uint32_t *) (dst + y * mw * 4u), mw);
                } else if (!src_is_vram && tile_mode != 0u) {
                    uint32_t mip_bytes = row_bytes * mh_pad;
                    uint8_t *tbuf      = (uint8_t *) malloc(mip_bytes);
                    uint8_t *lbuf      = (uint8_t *) malloc(mip_bytes);
                    if (tbuf && lbuf) {
                        radeon_mc_read_bytes(dev, src_addr, tbuf, mip_bytes);
                        rvk_detile_r100_mip(tbuf, lbuf, row_bytes, mh,
                                            !!(tile_mode & RADEON_TXO_MACRO_TILE),
                                            !!(tile_mode & RADEON_TXO_MICRO_TILE));
                        for (uint32_t y = 0; y < mh; y++)
                            rvk_decode_tex_row(fmt, lbuf + y * row_bytes, (uint32_t *) (dst + y * mw * 4u), mw);
                    }
                    free(lbuf);
                    free(tbuf);
                } else {
                    uint32_t copy_bytes = mw * cpp;
                    if (copy_bytes > sizeof(row_tmp))
                        copy_bytes = sizeof(row_tmp);
                    for (uint32_t y = 0; y < mh; y++) {
                        radeon_mc_read_bytes(dev, src_addr + y * row_bytes, row_tmp, copy_bytes);
                        rvk_decode_tex_row(fmt, row_tmp, (uint32_t *) (dst + y * mw * 4u), mw);
                    }
                }
                src_addr += row_bytes * mh_pad;
                vk->tex_staging_used = stg_off + mw * mh * 4u;
            }

            rvk_tex_upload_t *up = &vk->tex_uploads[vk->num_tex_uploads++];
            up->image            = e->image;
            up->src_img          = VK_NULL_HANDLE;
            up->w                = mw;
            up->h                = mh;
            up->src_x            = 0;
            up->src_y            = 0;
            up->dst_x            = 0;
            up->dst_y            = 0;
            up->mip_level        = m;
            up->array_layer      = f;
            up->staging_offset   = stg_off;
            up->preserve_dst     = 0u;
        }
    }

    if (radeon_do_log)
        vk->perf_tex_us += rvk_now_us() - t_tex0;
    vk->perf_tex_up++;

    e->used               = 1;
    e->is_cube            = is_cube;
    e->mc_addr            = mc_addr;
    memcpy(e->cubic_offset, &faces[1], 5 * sizeof(uint32_t));
    e->fmt                = fmt;
    e->w                  = w;
    e->h                  = h;
    e->pitch              = pitch;
    e->num_mips           = num_mips;
    e->tile_mode          = tile_mode;
    e->hash               = hash;
    e->span_sz            = span_sz;
    e->verified_block_gen = cur_block_gen;
    e->verified_cp_gen    = dev->r3d.cp_drain_gen;
    e->verified_tex_gen   = dev->r3d.tex_gen;
    e->vk_fmt             = vk_fmt;
    e->last_used          = ++vk->tex_lru_tick;
    e->last_batch_id      = vk->batch_id;
    if (new_slot >= 0)
        rvk_tex_hash_insert(vk, new_slot, mc_addr);
    return e->view;
}

/* ------------------------------------------------------------------ */
/* Render Target VRAM <-> Staging Conversion.                          */
/* ------------------------------------------------------------------ */
static uint32_t
rvk_color_cpp(uint32_t fmt)
{
    switch (fmt) {
        case RADEON_COLOR_FORMAT_RGB332:
        case RADEON_COLOR_FORMAT_Y8:
            return 1u;
        case RADEON_COLOR_FORMAT_ARGB1555:
        case RADEON_COLOR_FORMAT_RGB565:
        case RADEON_COLOR_FORMAT_ARGB4444:
            return 2u;
        default:
            return 4u;
    }
}

static uint32_t
rvk_depth_cpp(uint32_t fmt)
{
    return (fmt == RADEON_DEPTH_FORMAT_16BIT_INT_Z) ? 2u : 4u;
}

static void
rvk_release_staging_slot(radeon_t *dev, uint32_t slot)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (dev->scan_busy && dev->scan_dfb_slot == (int) slot)
        radeon_display_scanout_wait(dev);
    radeon_direct_fb_t *dfb = &dev->r3d.direct_fb[slot];
    if (!dfb->valid)
        return;
    uint32_t scanout_mc = radeon_mc_fb_start(dev) + radeon_mc_to_vram(dev, dev->display_base_addr + (dev->crtc_offset_latched & 0x07fffff8u));
    uint32_t cur_scan   = dev->svga.memaddr & dev->svga.vram_display_mask;
    if (scanout_mc == dfb->mc
        || (dev->svga.vc < dev->svga.dispend && cur_scan >= dfb->vram && cur_scan < dfb->vram + dfb->size))
        radeon_vk_materialize_direct_fb_slot(dev, (int) slot);
    else {
        dfb->valid = 0;
        if (vk)
            vk->dfb_render_gen[slot] = 0u;
    }
}

static void
rvk_upload_color_from_vram(radeon_t *dev, uint32_t w, uint32_t h,
                           uint32_t mc_off, uint32_t pitch_px, uint32_t fmt)
{
    radeon_vk_t *vk       = dev->r3d.vk;
    uint32_t     cpp      = rvk_color_cpp(fmt);
    int          is_vram  = radeon_mc_is_vram(dev, mc_off);
    uint32_t     vram_off = is_vram ? radeon_mc_to_vram(dev, mc_off) : 0u;
    uint32_t     stride   = (pitch_px >= w ? pitch_px : w) * cpp;
    uint32_t     up_end   = mc_off + h * stride;
    /* If direct_fb[0..1] holds un-materialized pixels for this exact target
       (e.g. an earlier presented backbuffer whose svga.vram copy still holds a
       stale pause menu), materialize it to svga.vram BEFORE releasing cur_slot
       and uploading from svga.vram! */
    if (is_vram) {
        for (int s = 0; s < 2; s++) {
            if (dev->r3d.direct_fb[s].valid
                && mc_off < dev->r3d.direct_fb[s].mc + dev->r3d.direct_fb[s].size
                && up_end > dev->r3d.direct_fb[s].mc) {
                radeon_vk_materialize_direct_fb_slot(dev, s);
            }
        }
    }
    rvk_release_staging_slot(dev, vk->cur_slot);
    uint32_t *dst_base = (uint32_t *) vk->rt_color_staging[vk->cur_slot].mapped;
    uint8_t   row_tmp[RVK_MAX_RT_W * 4u];

    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *src;
        if (is_vram) {
            uint32_t off = vram_off + y * stride;
            if (off + w * cpp > dev->vram_size)
                break;
            src = &dev->svga.vram[off];
        } else {
            uint32_t row_bytes = w * cpp;
            if (row_bytes > sizeof(row_tmp))
                row_bytes = sizeof(row_tmp);
            radeon_mc_read_bytes(dev, mc_off + y * stride, row_tmp, row_bytes);
            src = row_tmp;
        }
        uint32_t *dst = dst_base + y * w;

        switch (fmt) {
            case RADEON_COLOR_FORMAT_ARGB8888:
                memcpy(dst, src, w * 4u);
                break;
            case RADEON_COLOR_FORMAT_RGB565: {
                const uint16_t *p16 = (const uint16_t *) src;
                for (uint32_t x = 0; x < w; x++)
                    dst[x] = rvk_lut_rgb565[p16[x]];
                break;
            }
            case RADEON_COLOR_FORMAT_ARGB1555: {
                const uint16_t *p16 = (const uint16_t *) src;
                for (uint32_t x = 0; x < w; x++)
                    dst[x] = rvk_lut_argb1555[p16[x]];
                break;
            }
            case RADEON_COLOR_FORMAT_ARGB4444:
                for (uint32_t x = 0; x < w; x++) {
                    uint16_t p = ((const uint16_t *) src)[x];
                    uint32_t a = ((p >> 12) & 15u) * 17u;
                    uint32_t r = ((p >> 8) & 15u) * 17u;
                    uint32_t g = ((p >> 4) & 15u) * 17u;
                    uint32_t b = (p & 15u) * 17u;
                    dst[x]     = (a << 24) | (r << 16) | (g << 8) | b;
                }
                break;
            case RADEON_COLOR_FORMAT_RGB332:
                for (uint32_t x = 0; x < w; x++) {
                    uint8_t  p = src[x];
                    uint32_t r = ((uint32_t) ((p >> 5) & 7u) * 255u) / 7u;
                    uint32_t g = ((uint32_t) ((p >> 2) & 7u) * 255u) / 7u;
                    uint32_t b = ((uint32_t) (p & 3u) * 255u) / 3u;
                    dst[x]     = 0xff000000u | (r << 16) | (g << 8) | b;
                }
                break;
            case RADEON_COLOR_FORMAT_Y8:
                for (uint32_t x = 0; x < w; x++) {
                    uint32_t yv = src[x];
                    dst[x]      = 0xff000000u | (yv << 16) | (yv << 8) | yv;
                }
                break;
            default:
                memcpy(dst, src, w * 4u);
                break;
        }
    }
}

static void
rvk_readback_color_to_vram(radeon_t *dev, uint32_t stg_slot, uint32_t w, uint32_t h,
                           uint32_t mc_off, uint32_t pitch_px, uint32_t fmt)
{
    radeon_vk_t    *vk       = dev->r3d.vk;
    uint32_t        cpp      = rvk_color_cpp(fmt);
    int             is_vram  = radeon_mc_is_vram(dev, mc_off);
    uint32_t        stride   = (pitch_px >= w ? pitch_px : w) * cpp;
    const uint32_t *src_base = (const uint32_t *) vk->rt_color_staging[stg_slot].mapped;

    if (!is_vram) {
        /* Host-memory (AGP / PCI GART) render target readback (e.g. Catalyst R200
           OpenGL glReadPixels detiling/converting directly into an AGP scratch buffer). */
        uint8_t row_tmp[RVK_MAX_RT_W * 4u];
        for (uint32_t y = 0; y < h; y++) {
            const uint32_t *src = src_base + y * w;
            uint32_t        dst_mc = mc_off + y * stride;
            switch (fmt) {
                case RADEON_COLOR_FORMAT_ARGB8888:
                    radeon_mc_write_bytes(dev, dst_mc, (const uint8_t *) src, w * 4u);
                    break;
                case RADEON_COLOR_FORMAT_RGB565: {
                    uint16_t *p16 = (uint16_t *) row_tmp;
                    for (uint32_t x = 0; x < w; x++) {
                        uint32_t c = src[x];
                        uint16_t r = (uint16_t) ((c >> 19) & 31u);
                        uint16_t g = (uint16_t) ((c >> 10) & 63u);
                        uint16_t b = (uint16_t) ((c >> 3) & 31u);
                        p16[x]     = (uint16_t) ((r << 11) | (g << 5) | b);
                    }
                    radeon_mc_write_bytes(dev, dst_mc, row_tmp, w * 2u);
                    break;
                }
                case RADEON_COLOR_FORMAT_ARGB1555: {
                    uint16_t *p16 = (uint16_t *) row_tmp;
                    for (uint32_t x = 0; x < w; x++) {
                        uint32_t c = src[x];
                        uint16_t a = (c & 0x80000000u) ? 0x8000u : 0u;
                        uint16_t r = (uint16_t) ((c >> 19) & 31u);
                        uint16_t g = (uint16_t) ((c >> 11) & 31u);
                        uint16_t b = (uint16_t) ((c >> 3) & 31u);
                        p16[x]     = (uint16_t) (a | (r << 10) | (g << 5) | b);
                    }
                    radeon_mc_write_bytes(dev, dst_mc, row_tmp, w * 2u);
                    break;
                }
                case RADEON_COLOR_FORMAT_ARGB4444: {
                    uint16_t *p16 = (uint16_t *) row_tmp;
                    for (uint32_t x = 0; x < w; x++) {
                        uint32_t c = src[x];
                        uint16_t a = (uint16_t) ((c >> 28) & 15u);
                        uint16_t r = (uint16_t) ((c >> 20) & 15u);
                        uint16_t g = (uint16_t) ((c >> 12) & 15u);
                        uint16_t b = (uint16_t) ((c >> 4) & 15u);
                        p16[x]     = (uint16_t) ((a << 12) | (r << 8) | (g << 4) | b);
                    }
                    radeon_mc_write_bytes(dev, dst_mc, row_tmp, w * 2u);
                    break;
                }
                case RADEON_COLOR_FORMAT_RGB332:
                    for (uint32_t x = 0; x < w; x++) {
                        uint32_t c = src[x];
                        row_tmp[x] = (uint8_t) (((c >> 16) & 0xe0u) | ((c >> 11) & 0x1cu) | ((c >> 6) & 0x03u));
                    }
                    radeon_mc_write_bytes(dev, dst_mc, row_tmp, w);
                    break;
                case RADEON_COLOR_FORMAT_Y8:
                    for (uint32_t x = 0; x < w; x++)
                        row_tmp[x] = (uint8_t) (src[x] & 0xffu);
                    radeon_mc_write_bytes(dev, dst_mc, row_tmp, w);
                    break;
                default:
                    radeon_mc_write_bytes(dev, dst_mc, (const uint8_t *) src, w * 4u);
                    break;
            }
        }
        return;
    }

    uint32_t vram_off = radeon_mc_to_vram(dev, mc_off);

    if (fmt == RADEON_COLOR_FORMAT_ARGB8888 && stride == w * 4u
        && vram_off + h * stride <= dev->vram_size) {
        /* Copy in <=256 KB temporal chunks so CRT memcpy stays on temporal AVX2 stores
           and keeps the framebuffer hot in L3 cache for svga_render_32bpp_highres. */
        size_t         rem = (size_t) h * (size_t) stride;
        const uint8_t *sp  = (const uint8_t *) src_base;
        uint8_t       *dp  = &dev->svga.vram[vram_off];
        while (rem > 0u) {
            size_t chunk = (rem > 262144u) ? 262144u : rem;
            memcpy(dp, sp, chunk);
            dp += chunk;
            sp += chunk;
            rem -= chunk;
        }
    } else for (uint32_t y = 0; y < h; y++) {
        uint32_t off = vram_off + y * stride;
        if (off + w * cpp > dev->vram_size)
            break;
        const uint32_t *src = src_base + y * w;
        uint8_t        *dst = &dev->svga.vram[off];

        switch (fmt) {
            case RADEON_COLOR_FORMAT_ARGB8888:
                memcpy(dst, src, w * 4u);
                break;
            case RADEON_COLOR_FORMAT_RGB565:
                for (uint32_t x = 0; x < w; x++) {
                    uint32_t c = src[x];
                    uint16_t r = (uint16_t) ((c >> 19) & 31u);
                    uint16_t g = (uint16_t) ((c >> 10) & 63u);
                    uint16_t b = (uint16_t) ((c >> 3) & 31u);
                    ((uint16_t *) dst)[x] = (uint16_t) ((r << 11) | (g << 5) | b);
                }
                break;
            case RADEON_COLOR_FORMAT_ARGB1555:
                for (uint32_t x = 0; x < w; x++) {
                    uint32_t c = src[x];
                    uint16_t a = (c & 0x80000000u) ? 0x8000u : 0u;
                    uint16_t r = (uint16_t) ((c >> 19) & 31u);
                    uint16_t g = (uint16_t) ((c >> 11) & 31u);
                    uint16_t b = (uint16_t) ((c >> 3) & 31u);
                    ((uint16_t *) dst)[x] = (uint16_t) (a | (r << 10) | (g << 5) | b);
                }
                break;
            case RADEON_COLOR_FORMAT_ARGB4444:
                for (uint32_t x = 0; x < w; x++) {
                    uint32_t c = src[x];
                    uint16_t a = (uint16_t) ((c >> 28) & 15u);
                    uint16_t r = (uint16_t) ((c >> 20) & 15u);
                    uint16_t g = (uint16_t) ((c >> 12) & 15u);
                    uint16_t b = (uint16_t) ((c >> 4) & 15u);
                    ((uint16_t *) dst)[x] = (uint16_t) ((a << 12) | (r << 8) | (g << 4) | b);
                }
                break;
            default:
                memcpy(dst, src, w * 4u);
                break;
        }
    }

    uint32_t total_bytes = h * stride;
    if (vram_off < dev->vram_size) {
        if (vram_off + total_bytes > dev->vram_size)
            total_bytes = dev->vram_size - vram_off;
        if (total_bytes > 0) {
            uint32_t p0   = vram_off >> 12;
            uint32_t p1   = (vram_off + total_bytes - 1u) >> 12;
            uint8_t  mark = (dev->svga.vc >= dev->svga.dispend) ? 1u : (uint8_t) dev->svga.monitor->mon_changeframecount;
            for (uint32_t p = p0; p <= p1; p++)
                dev->svga.changedvram[p] = mark;
            radeon_mark_vram_dirty_blocks(dev, vram_off, total_bytes);
        }
    }
}

static void
rvk_upload_depth_from_vram(radeon_t *dev, uint32_t w, uint32_t h,
                           uint32_t mc_off, uint32_t pitch_px, uint32_t dfmt)
{
    radeon_vk_t *vk       = dev->r3d.vk;
    uint32_t     cpp      = rvk_depth_cpp(dfmt);
    uint32_t     vram_off = radeon_mc_to_vram(dev, mc_off);
    uint32_t     stride   = (pitch_px >= w ? pitch_px : w) * cpp;
    float       *d_dst    = (float *) vk->rt_depth_staging.mapped;
    uint8_t     *s_dst    = (uint8_t *) vk->rt_stencil_staging.mapped;

    for (uint32_t y = 0; y < h; y++) {
        uint32_t off = vram_off + y * stride;
        if (off + w * cpp > dev->vram_size)
            break;
        const uint8_t *src = &dev->svga.vram[off];
        float         *dr  = d_dst + y * w;
        uint8_t       *sr  = s_dst + y * w;

        if (dfmt == RADEON_DEPTH_FORMAT_16BIT_INT_Z) {
            const uint16_t *p16 = (const uint16_t *) src;
            for (uint32_t x = 0; x < w; x++) {
                dr[x] = (float) p16[x] * (1.0f / 65535.0f);
                sr[x] = 0;
            }
        } else if (dfmt == RADEON_DEPTH_FORMAT_24BIT_INT_Z) {
            const uint32_t *p32 = (const uint32_t *) src;
            uint32_t        x   = 0u;
#    if defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
            const __m128i zmask = _mm_set1_epi32(0x00ffffff);
            const __m128  zinv  = _mm_set1_ps(1.0f / 16777215.0f);
            for (; x + 4u <= w; x += 4u) {
                __m128i v = _mm_loadu_si128((const __m128i *) (p32 + x));
                __m128  f = _mm_mul_ps(_mm_cvtepi32_ps(_mm_and_si128(v, zmask)), zinv);
                _mm_storeu_ps(dr + x, f);
                uint32_t s4 = (p32[x + 0u] >> 24)
                    | ((p32[x + 1u] >> 16) & 0x0000ff00u)
                    | ((p32[x + 2u] >> 8) & 0x00ff0000u)
                    | (p32[x + 3u] & 0xff000000u);
                memcpy(sr + x, &s4, 4u);
            }
#    endif
            for (; x < w; x++) {
                dr[x] = (float) (p32[x] & 0x00ffffffu) * (1.0f / 16777215.0f);
                sr[x] = (uint8_t) (p32[x] >> 24);
            }
        } else if (dfmt == RADEON_DEPTH_FORMAT_32BIT_FLOAT_Z) {
            memcpy(dr, src, w * 4u);
            memset(sr, 0, w);
        } else {
            const uint32_t *p32 = (const uint32_t *) src;
            for (uint32_t x = 0; x < w; x++) {
                dr[x] = (float) ((double) p32[x] * (1.0 / 4294967295.0));
                sr[x] = 0;
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* Public Backend API: Draw & Flush.                                   */
/* ------------------------------------------------------------------ */
static float
rvk_u32_to_f32(uint32_t u)
{
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

void *
radeon_vk_try_reserve_vb(radeon_t *dev, uint32_t max_verts, uint32_t vtx_stride, uint32_t max_indices)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready || !vk->vb.mapped || max_verts == 0u)
        return NULL;

    uint32_t color_off   = dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK;
    uint32_t color_pitch = dev->r3d.rb3d_colorpitch & RADEON_COLORPITCH_MASK;
    uint32_t color_fmt   = (dev->r3d.rb3d_cntl >> RADEON_RB3D_COLOR_FORMAT_SHIFT) & 0x0fu;
    if (vk->num_draws >= RVK_MAX_DRAWS)
        return NULL;
    if (vk->num_draws > 0u) {
        uint32_t rt_w = 0u, rt_h = 0u;
        radeon_3d_rt_dims(dev, &rt_w, &rt_h);
        if (rt_w < vk->rt_w && vk->batch_color_offset == color_off && vk->batch_color_pitch == color_pitch)
            rt_w = vk->rt_w;
        if (rt_h < vk->rt_h && vk->batch_color_offset == color_off && vk->batch_color_pitch == color_pitch)
            rt_h = vk->rt_h;
        if (vk->rt_w != rt_w || vk->rt_h != rt_h
            || vk->batch_color_offset != color_off
            || vk->batch_color_pitch != color_pitch
            || vk->batch_color_fmt != color_fmt)
            return NULL;
    }

    uint32_t vb_off   = rvk_align_vb(vk->vb_used, vtx_stride);
    uint32_t vb_bytes = max_verts * vtx_stride;
    uint32_t ib_alloc = rvk_align_up(max_indices * (uint32_t) sizeof(uint16_t), 16u);
    if (vb_off + vb_bytes > vk->vb_limit
        || vk->ib_used + ib_alloc > vk->ib_limit
        || vk->ubo_used + vk->ubo_stride > vk->ubo_limit
        || vk->num_tex_uploads + 36u >= RVK_MAX_TEX_UPLOADS
        || vk->tex_staging_used + (4u * 1024u * 1024u) > vk->tex_staging_limit)
        return NULL;

    return (uint8_t *) vk->vb.mapped + vb_off;
}

void
radeon_vk_draw(radeon_t *dev, uint32_t prim_type, int tcl_en, int compact_vtx,
               const void *verts, uint32_t num_verts,
               const uint16_t *indices, uint32_t num_indices, int32_t vtx_bias)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready || num_verts == 0u)
        return;

    uint64_t t_draw0  = radeon_do_log ? rvk_now_us() : 0u;
    uint64_t t_flush0 = vk->perf_flush_nested_us;

    uint32_t rt_w        = 0u;
    uint32_t rt_h        = 0u;
    uint32_t color_off   = dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK;
    uint32_t color_pitch = dev->r3d.rb3d_colorpitch & RADEON_COLORPITCH_MASK;
    radeon_3d_rt_dims(dev, &rt_w, &rt_h);
    if (rt_w == 0u || rt_h == 0u)
        return;

    /* Never shrink an active offscreen RT if RE_WIDTH_HEIGHT shrinks for a sub-viewport. */
    if (vk->fb != VK_NULL_HANDLE
        && vk->batch_color_offset == color_off
        && vk->batch_color_pitch == color_pitch) {
        if (rt_w < vk->rt_w)
            rt_w = vk->rt_w;
        if (rt_h < vk->rt_h)
            rt_h = vk->rt_h;
    }

    uint32_t color_fmt   = (dev->r3d.rb3d_cntl >> RADEON_RB3D_COLOR_FORMAT_SHIFT) & 0x0fu;
    uint32_t depth_off   = dev->r3d.rb3d_depthoffset & RADEON_COLOROFFSET_MASK;
    uint32_t depth_pitch = dev->r3d.rb3d_depthpitch & RADEON_DEPTHPITCH_MASK;
    uint32_t depth_fmt   = dev->r3d.rb3d_zstencilcntl & RADEON_DEPTH_FORMAT_MASK;

    /* If render target identity or size changed mid-batch, flush previous batch first. */
    if (vk->num_draws > 0u
        && (vk->rt_w != rt_w || vk->rt_h < rt_h || (vk->rt_h - rt_h) > 16u
            || vk->batch_color_offset != color_off
            || vk->batch_color_pitch != color_pitch
            || vk->batch_color_fmt != color_fmt)) {
        radeon_vk_flush(dev);
    }

    if (!rvk_ensure_rt(dev, vk, rt_w, rt_h, color_off, color_pitch))
        return;

    uint32_t vtx_stride = (compact_vtx == 6) ? (uint32_t) sizeof(radeon_r200_vertex_t)
        : ((compact_vtx == 10) ? 16u
           : ((compact_vtx == 3 || compact_vtx == 9 || compact_vtx == 12) ? 24u
              : ((compact_vtx == 16) ? 36u
                 : ((compact_vtx == 5 || compact_vtx == 11 || compact_vtx == 13 || compact_vtx == 15) ? 40u
                    : ((compact_vtx == 14) ? 48u
                       : ((compact_vtx == 2 || compact_vtx == 4 || compact_vtx == 7 || compact_vtx == 8) ? (uint32_t) sizeof(radeon_vk_vtx32_t)
                          : ((compact_vtx == 1) ? (uint32_t) sizeof(radeon_vk_vtx64_t)
                             : (uint32_t) sizeof(radeon_vk_vertex_t))))))));
    uint32_t vb_bytes   = num_verts * vtx_stride;
    uint32_t ib_bytes   = num_indices * (uint32_t) sizeof(uint16_t);
    uint32_t ib_alloc   = rvk_align_up(ib_bytes, 16u);
    if (rvk_align_vb(vk->vb_used, vtx_stride) + vb_bytes > vk->vb_limit
        || vk->ib_used + ib_alloc > vk->ib_limit
        || vk->ubo_used + vk->ubo_stride > vk->ubo_limit) {
        radeon_vk_flush_ex(dev, 0, 1, 1);
    } else if (vk->num_draws >= RVK_MAX_DRAWS) {
        radeon_vk_flush_ex(dev, 0, 0, 0);
    }
    if (RVK_VB_DEF_BYTES + 144u + vb_bytes > (vk->vb.size >> 1) || ib_alloc > (vk->ib.size >> 1))
        return;

    if (vk->num_draws == 0u) {
        vk->batch_color_offset = color_off;
        vk->batch_color_pitch  = color_pitch;
        vk->batch_color_fmt    = color_fmt;
        vk->batch_depth_offset = depth_off;
        vk->batch_depth_pitch  = depth_pitch;
        vk->batch_depth_fmt    = depth_fmt;
        vk->batch_uses_depth   = 0;
        vk->batch_writes_depth = 0;
    }

    int z_en = !!(dev->r3d.rb3d_cntl & RADEON_Z_ENABLE);
    int s_en = !!(dev->r3d.rb3d_cntl & RADEON_STENCIL_ENABLE);
    int z_wr = !!(dev->r3d.rb3d_zstencilcntl & RADEON_Z_WRITE_ENABLE);
    if (z_en || s_en) {
        vk->batch_uses_depth   = 1;
        vk->batch_depth_offset = depth_off;
        vk->batch_depth_pitch  = depth_pitch;
        vk->batch_depth_fmt    = depth_fmt;
        if (z_wr || s_en)
            vk->batch_writes_depth = 1;
    }

    /* Resolve textures BEFORE recording the draw (3 units on R100, 6 units + cubemaps on R200) */
    VkImageView tex_views[6];
    VkSampler   tex_samplers[6];
    VkImageView cube_views[6];
    VkSampler   cube_samplers[6];
    uint32_t    tex_w[6];
    uint32_t    tex_h[6];
    uint32_t    tex_img_w[6];
    uint32_t    tex_img_h[6];
    for (int u = 0; u < 6; u++) {
        tex_views[u]     = vk->dummy_view;
        tex_samplers[u]  = vk->dummy_sampler;
        cube_views[u]    = vk->dummy_cube_view;
        cube_samplers[u] = vk->dummy_sampler;
        tex_w[u]         = 1u;
        tex_h[u]         = 1u;
        tex_img_w[u]     = 1u;
        tex_img_h[u]     = 1u;
    }

    if (dev->is_r200) {
        int      mp_en   = !!(dev->r3d.pp_cntl & R200_PP_CNTL_MULTI_PASS_ENABLE);
        uint32_t p2_mask = (dev->r3d.pp_cntl >> 4) & 0x3fu;
        uint32_t p1_mask = mp_en ? (dev->r200.pp_cntl_x & 0x3fu) : 0u;
        uint32_t u_mask  = p2_mask | p1_mask;
        while (u_mask) {
            int      u      = __builtin_ctz(u_mask);
            uint32_t ub     = 1u << u;
            u_mask         &= u_mask - 1u;
            int      p2_en  = !!(p2_mask & ub);
            int      p1_en  = !!(p1_mask & ub);
            int      p2_dis = p2_en && !!(dev->r200.tex[u].format & R200_TXFORMAT_LOOKUP_DISABLE);
            int      p1_dis = p1_en && !!(dev->r200.tex[u].multi_ctl & 1u);
            if ((!p2_en || p2_dis) && (!p1_en || p1_dis))
                continue;
            uint32_t    mips    = 1u;
            int         is_cube = 0;
            uint32_t    raw_off = dev->r200.tex[u].offset;
            uint32_t    txfmt   = dev->r200.tex[u].format;
            uint32_t    txfmtx  = dev->r200.tex[u].format_x;
            uint32_t    txfilt  = dev->r200.tex[u].filter;
            VkImageView view;
            int         p2_cube = p2_en && (((txfmtx >> 16) & 7u) == 1u);
            int         p1_cube = p1_en && (((dev->r200.tex[u].multi_ctl >> 1) & 7u) == 1u);
            int         cube_q  = !!(txfmt & RADEON_TXFORMAT_CUBIC_MAP_ENABLE) || p2_cube || p1_cube;
            if (vk->last_tex_valid[u]
                && vk->last_tex_is_cube[u] == (uint8_t) cube_q
                && vk->last_tex_off[u] == raw_off
                && vk->last_tex_fmt[u] == txfmt
                && vk->last_tex_filt[u] == txfilt
                && vk->last_tex_size[u] == dev->r200.tex[u].size
                && vk->last_tex_pitch[u] == dev->r200.tex[u].pitch
                && (!cube_q || memcmp(vk->last_tex_cubic_off[u], dev->r200.tex[u].cubic_offset, 5 * sizeof(uint32_t)) == 0)
                && ((vk->last_tex_is_vram[u] && vk->last_tex_gen[u] == dev->r3d.tex_gen)
                    || (!vk->last_tex_is_vram[u] && vk->last_tex_cp_gen[u] == dev->r3d.cp_drain_gen && dev->r3d.cp_drain_gen != 0u))) {
                is_cube      = cube_q;
                tex_w[u]     = vk->last_tex_w[u];
                tex_h[u]     = vk->last_tex_h[u];
                tex_img_w[u] = vk->last_tex_w[u];
                tex_img_h[u] = vk->last_tex_h[u];
                mips         = vk->last_tex_mips[u];
                view         = vk->last_tex_view[u];
            } else {
                view = rvk_get_r200_texture(dev, u, &tex_w[u], &tex_h[u], &tex_img_w[u], &tex_img_h[u], &mips, &is_cube);
            }
            VkSampler samp;
            if (vk->last_unit_samp_valid[u]
                && vk->last_unit_samp_filt[u] == txfilt
                && vk->last_unit_samp_fmtx[u] == txfmtx
                && vk->last_unit_samp_mips[u] == mips) {
                samp = vk->last_unit_samp[u];
            } else {
                samp                       = rvk_get_sampler_ex(vk, txfilt, txfmtx, mips, 1);
                vk->last_unit_samp_valid[u] = 1;
                vk->last_unit_samp_filt[u]  = txfilt;
                vk->last_unit_samp_fmtx[u]  = txfmtx;
                vk->last_unit_samp_mips[u]  = mips;
                vk->last_unit_samp[u]       = samp;
            }
            if (is_cube) {
                cube_views[u]    = view;
                cube_samplers[u] = samp;
            } else {
                tex_views[u]    = view;
                tex_samplers[u] = samp;
            }
        }
    } else {
        for (int u = 0; u < 3; u++) {
            if (dev->r3d.pp_cntl & (RADEON_TEX_0_ENABLE << u)) {
                uint32_t mips = 1u;
                tex_views[u]    = rvk_get_texture(dev, u, &tex_w[u], &tex_h[u], &tex_img_w[u], &tex_img_h[u], &mips);
                tex_samplers[u] = rvk_get_sampler(vk, dev->r3d.tex[u].filter, mips);
            }
        }
    }

    /* Re-check batch target after potential flush inside rvk_get_texture */
    if (vk->num_draws == 0u) {
        vk->batch_color_offset = color_off;
        vk->batch_color_pitch  = color_pitch;
        vk->batch_color_fmt    = color_fmt;
        vk->batch_depth_offset = depth_off;
        vk->batch_depth_pitch  = depth_pitch;
        vk->batch_depth_fmt    = depth_fmt;
        if (z_en || s_en) {
            vk->batch_uses_depth = 1;
            if (z_wr || s_en)
                vk->batch_writes_depth = 1;
        }
    }

    /* Fast-path raw-register pipeline cache check (skips pkey build + memcmp on ~75% of draws) */
    VkPipeline pipe;
    if (vk->has_last_pipe_raw
        && vk->last_pipe_prim == prim_type
        && vk->last_pipe_compact == compact_vtx
        && vk->last_pipe_rb3d == dev->r3d.rb3d_cntl
        && vk->last_pipe_zs == dev->r3d.rb3d_zstencilcntl
        && vk->last_pipe_bl == dev->r3d.rb3d_blendcntl
        && (!dev->is_r200
            || (vk->last_pipe_ab == dev->r200.rb3d_ablendcntl
                && vk->last_pipe_cb == dev->r200.rb3d_cblendcntl))
        && vk->last_pipe_pm == dev->r3d.rb3d_planemask
        && vk->last_pipe_se == dev->r3d.se_cntl) {
        pipe = vk->last_pipe;
    } else {
        /* Build pipeline key */
        rvk_pipe_key_t pkey;
        memset(&pkey, 0, sizeof(pkey));
        pkey.compact_vtx = (uint32_t) compact_vtx;

        switch (prim_type) {
            case RADEON_VF_PRIM_TYPE_POINT_LIST:
            case RADEON_VF_PRIM_TYPE_POINT_LIST_3:
                pkey.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
                break;
            case RADEON_VF_PRIM_TYPE_LINE_LIST:
            case RADEON_VF_PRIM_TYPE_LINE_LIST_3:
                pkey.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
                break;
            case RADEON_VF_PRIM_TYPE_LINE_STRIP:
                pkey.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
                break;
            case RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP:
                pkey.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
                break;
            case RADEON_VF_PRIM_TYPE_TRIANGLE_FAN:
                pkey.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
                break;
            default:
                pkey.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
                break;
        }

        /* Culling: RECT_LIST is never culled. Otherwise SE_CNTL / TCL cull settings. */
        int is_tri = (pkey.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
                      || pkey.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
                      || pkey.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN);
        if (prim_type == RADEON_VF_PRIM_TYPE_RECTANGLE_LIST || !is_tri) {
            pkey.cull_mode  = VK_CULL_MODE_NONE;
            pkey.front_face = VK_FRONT_FACE_CLOCKWISE;
        } else {
            uint32_t se       = dev->r3d.se_cntl;
            int      ff_solid = !!((se >> 3) & 3u);
            int      bf_solid = !!((se >> 1) & 3u);
            int      ff_ccw   = !!(se & RADEON_FFACE_CULL_CCW);
            if (ff_solid && bf_solid)
                pkey.cull_mode = VK_CULL_MODE_NONE;
            else if (ff_solid && !bf_solid)
                pkey.cull_mode = VK_CULL_MODE_BACK_BIT;
            else if (!ff_solid && bf_solid)
                pkey.cull_mode = VK_CULL_MODE_FRONT_BIT;
            else
                pkey.cull_mode = VK_CULL_MODE_FRONT_AND_BACK;
            pkey.front_face = ff_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        }

        pkey.z_enable       = (uint32_t) z_en;
        pkey.z_write        = (uint32_t) z_wr;
        pkey.z_func         = (dev->r3d.rb3d_zstencilcntl >> RADEON_Z_TEST_SHIFT) & 7u;
        pkey.stencil_enable = (uint32_t) s_en;
        pkey.stencil_func   = (dev->r3d.rb3d_zstencilcntl >> RADEON_STENCIL_TEST_SHIFT) & 7u;
        pkey.stencil_fail   = (dev->r3d.rb3d_zstencilcntl >> RADEON_STENCIL_FAIL_SHIFT) & 7u;
        pkey.stencil_zpass  = (dev->r3d.rb3d_zstencilcntl >> RADEON_STENCIL_ZPASS_SHIFT) & 7u;
        pkey.stencil_zfail  = (dev->r3d.rb3d_zstencilcntl >> RADEON_STENCIL_ZFAIL_SHIFT) & 7u;

        pkey.blend_enable = !!(dev->r3d.rb3d_cntl & RADEON_ALPHA_BLEND_ENABLE);
        if (dev->is_r200 && (dev->r3d.rb3d_cntl & R200_RB3D_SEPARATE_ALPHA_ENABLE)) {
            pkey.sep_alpha   = 1u;
            pkey.blend_op    = (dev->r200.rb3d_cblendcntl >> RADEON_COMB_FCN_SHIFT) & 7u;
            pkey.src_blend   = (dev->r200.rb3d_cblendcntl >> RADEON_SRC_BLEND_SHIFT) & 63u;
            pkey.dst_blend   = (dev->r200.rb3d_cblendcntl >> RADEON_DST_BLEND_SHIFT) & 63u;
            pkey.blend_op_a  = (dev->r200.rb3d_ablendcntl >> RADEON_COMB_FCN_SHIFT) & 7u;
            pkey.src_blend_a = (dev->r200.rb3d_ablendcntl >> RADEON_SRC_BLEND_SHIFT) & 63u;
            pkey.dst_blend_a = (dev->r200.rb3d_ablendcntl >> RADEON_DST_BLEND_SHIFT) & 63u;
        } else {
            pkey.sep_alpha = 0u;
            pkey.blend_op  = (dev->r3d.rb3d_blendcntl >> RADEON_COMB_FCN_SHIFT) & (dev->is_r200 ? 7u : 3u);
            pkey.src_blend = (dev->r3d.rb3d_blendcntl >> RADEON_SRC_BLEND_SHIFT) & 63u;
            pkey.dst_blend = (dev->r3d.rb3d_blendcntl >> RADEON_DST_BLEND_SHIFT) & 63u;
        }

        if (dev->r3d.rb3d_cntl & RADEON_PLANE_MASK_ENABLE) {
            uint32_t pm = dev->r3d.rb3d_planemask;
            pkey.color_mask = ((pm & 0x00ff0000u) ? VK_COLOR_COMPONENT_R_BIT : 0u)
                | ((pm & 0x0000ff00u) ? VK_COLOR_COMPONENT_G_BIT : 0u)
                | ((pm & 0x000000ffu) ? VK_COLOR_COMPONENT_B_BIT : 0u)
                | ((pm & 0xff000000u) ? VK_COLOR_COMPONENT_A_BIT : 0u);
        } else {
            pkey.color_mask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        }
        pkey.depth_bias = !!(dev->r3d.se_cntl & RADEON_ZBIAS_ENABLE_TRI);

        pipe = rvk_get_pipeline(vk, &pkey);
        if (pipe == VK_NULL_HANDLE)
            return;
        vk->has_last_pipe_raw = 1;
        vk->last_pipe_prim    = prim_type;
        vk->last_pipe_compact = compact_vtx;
        vk->last_pipe_rb3d    = dev->r3d.rb3d_cntl;
        vk->last_pipe_zs      = dev->r3d.rb3d_zstencilcntl;
        vk->last_pipe_bl      = dev->r3d.rb3d_blendcntl;
        vk->last_pipe_ab      = dev->r200.rb3d_ablendcntl;
        vk->last_pipe_cb      = dev->r200.rb3d_cblendcntl;
        vk->last_pipe_pm      = dev->r3d.rb3d_planemask;
        vk->last_pipe_se      = dev->r3d.se_cntl;
    }

    /* Populate UBO snapshot */
    uint32_t ubo_off;
    if (dev->is_r200) {
        int tex_same = 1;
        for (int s = 0; s < 6; s++) {
            if (vk->last_ubo_tex_w[s] != tex_w[s] || vk->last_ubo_tex_h[s] != tex_h[s]
                || vk->last_ubo_tex_img_w[s] != tex_img_w[s] || vk->last_ubo_tex_img_h[s] != tex_img_h[s]) {
                tex_same = 0;
                break;
            }
        }
        if (vk->has_last_ubo
            && vk->last_ubo_gen == dev->r3d.ubo_gen
            && vk->last_ubo_tcl_en == tcl_en
            && vk->last_ubo_rt_w == vk->rt_w
            && vk->last_ubo_rt_h == vk->rt_h
            && tex_same) {
            ubo_off = vk->last_ubo_off;
        } else {
            ubo_off = vk->ubo_used;
            rvk_r200_ubo_t tmp;
            tmp.rt_size[0]      = (float) vk->rt_w;
            tmp.rt_size[1]      = (float) vk->rt_h;
            tmp.rt_size[2]      = 1.0f / (float) vk->rt_w;
            tmp.rt_size[3]      = 1.0f / (float) vk->rt_h;
            tmp.vport_scale[0]  = rvk_u32_to_f32(dev->r3d.se_vport_xscale);
            tmp.vport_scale[1]  = rvk_u32_to_f32(dev->r3d.se_vport_yscale);
            tmp.vport_scale[2]  = rvk_u32_to_f32(dev->r3d.se_vport_zscale);
            tmp.vport_scale[3]  = (float) (dev->r200.re_pointsize & 0xffffu) * (1.0f / 16.0f);
            tmp.vport_offset[0] = rvk_u32_to_f32(dev->r3d.se_vport_xoffset);
            tmp.vport_offset[1] = rvk_u32_to_f32(dev->r3d.se_vport_yoffset);
            tmp.vport_offset[2] = rvk_u32_to_f32(dev->r3d.se_vport_zoffset);
            tmp.vport_offset[3] = (float) ((dev->r200.re_pointsize >> 16) & 0xffffu) * (1.0f / 16.0f);

            tmp.vap_vte[0]      = dev->r200.se_vap_cntl;
            tmp.vap_vte[1]      = dev->r200.se_vte_cntl;
            tmp.vap_vte[2]      = dev->r3d.se_cntl;
            tmp.vap_vte[3]      = dev->r200.re_cntl;
            tmp.vtx_fmt[0]      = dev->r200.se_vtx_fmt_0;
            tmp.vtx_fmt[1]      = dev->r200.se_vtx_fmt_1;
            tmp.vtx_fmt[2]      = dev->r200.tcl_output_vtx_comp_sel;
            tmp.vtx_fmt[3]      = dev->r200.se_vtx_state_cntl;
            tmp.pp_regs[0]      = dev->r3d.pp_cntl;
            tmp.pp_regs[1]      = dev->r200.pp_cntl_x;
            tmp.pp_regs[2]      = dev->r3d.pp_misc;
            tmp.pp_regs[3]      = dev->r3d.pp_fog_color;
            tmp.pp_regs2[0]     = dev->r3d.re_solid_color;
            tmp.pp_regs2[1]     = dev->r200.vap_pvs_cntl_1;
            tmp.pp_regs2[2]     = dev->r200.vap_pvs_cntl_2;
            tmp.pp_regs2[3]     = dev->r200.tcl_ucp_vert_blend_ctl;
            tmp.mat_sel0[0]     = dev->r200.tcl_matrix_sel[0];
            tmp.mat_sel0[1]     = dev->r200.tcl_matrix_sel[1];
            tmp.mat_sel0[2]     = dev->r200.tcl_matrix_sel[2];
            tmp.mat_sel0[3]     = dev->r200.tcl_matrix_sel[3];
            tmp.mat_sel1[0]     = dev->r200.tcl_matrix_sel[4];
            tmp.mat_sel1[1]     = dev->r200.tcl_point_sprite_cntl;
            tmp.mat_sel1[2]     = dev->r200.tcl_light_model_ctl[0];
            tmp.mat_sel1[3]     = dev->r200.tcl_light_model_ctl[1];
            for (int i = 0; i < 4; i++) {
                tmp.per_light[i]   = dev->r200.tcl_per_light_ctl[i];
                tmp.tex_proc[i]    = dev->r200.tcl_tex_proc_ctl[i];
                tmp.in_vtx_addr[i] = dev->r200.tcl_input_vtx_vec_addr[i];
            }
            static const float rvk_inv_pow2[12] = {
                1.0f, 0.5f, 0.25f, 0.125f, 0.0625f, 0.03125f,
                0.015625f, 0.0078125f, 0.00390625f, 0.001953125f,
                0.0009765625f, 0.00048828125f
            };
            for (int s = 0; s < 6; s++) {
                uint32_t tfmt = dev->r200.tex[s].format;
                uint32_t tflt = dev->r200.tex[s].filter;
                uint32_t minf = (tflt >> 1) & 15u;
                if (((tflt >> 16) & 15u) > 0u && minf >= 2u && minf != 8u && minf != 9u)
                    tfmt &= ~RADEON_TXFORMAT_NON_POWER2;
                tmp.txformat[s]    = tfmt;
                tmp.txformat_x[s]  = dev->r200.tex[s].format_x;
                tmp.txmulti_ctl[s] = dev->r200.tex[s].multi_ctl;
                tmp.txfilter[s]    = tflt;
                uint32_t iw        = tex_img_w[s];
                uint32_t ih        = tex_img_h[s];
                if (iw <= 1u && ih <= 1u) {
                    tmp.tex_dims[s][0] = 1.0f;
                    tmp.tex_dims[s][1] = 1.0f;
                    tmp.tex_dims[s][2] = 1.0f;
                    tmp.tex_dims[s][3] = 1.0f;
                } else {
                    float inv_w        = ((iw & (iw - 1u)) == 0u && iw <= 2048u) ? rvk_inv_pow2[__builtin_ctz(iw)] : (1.0f / (float) iw);
                    float inv_h        = ((ih & (ih - 1u)) == 0u && ih <= 2048u) ? rvk_inv_pow2[__builtin_ctz(ih)] : (1.0f / (float) ih);
                    tmp.tex_dims[s][0] = (tex_w[s] < iw) ? ((float) tex_w[s] * inv_w) : 1.0f;
                    tmp.tex_dims[s][1] = (tex_h[s] < ih) ? ((float) tex_h[s] * inv_h) : 1.0f;
                    tmp.tex_dims[s][2] = inv_w;
                    tmp.tex_dims[s][3] = inv_h;
                }
            }
            tmp.txformat[6]    = 0u;
            tmp.txformat[7]    = 0u;
            tmp.txformat_x[6]  = 0u;
            tmp.txformat_x[7]  = 0u;
            tmp.txmulti_ctl[6] = 0u;
            tmp.txmulti_ctl[7] = 0u;
            tmp.txfilter[6]    = 0u;
            tmp.txfilter[7]    = 0u;
            if (!vk->has_tfactor_cache || memcmp(vk->last_tfactor_raw, dev->r200.tfactor, sizeof(vk->last_tfactor_raw)) != 0) {
                for (int s = 0; s < 8; s++) {
                    uint32_t tf              = dev->r200.tfactor[s];
                    vk->last_tfactor_raw[s]  = tf;
                    vk->last_tfactor_f[s][0] = (float) ((tf >> 16) & 0xffu) * (1.0f / 255.0f);
                    vk->last_tfactor_f[s][1] = (float) ((tf >> 8) & 0xffu) * (1.0f / 255.0f);
                    vk->last_tfactor_f[s][2] = (float) (tf & 0xffu) * (1.0f / 255.0f);
                    vk->last_tfactor_f[s][3] = (float) ((tf >> 24) & 0xffu) * (1.0f / 255.0f);
                }
                vk->has_tfactor_cache = 1;
            }
            memcpy(tmp.tfactor, vk->last_tfactor_f, sizeof(tmp.tfactor));
            memcpy(tmp.stage, dev->r200.stage, sizeof(tmp.stage));

            uint8_t *dst_u = (uint8_t *) vk->ubo.mapped + ubo_off;
            rvk_copy_wc(dst_u, &tmp, offsetof(rvk_r200_ubo_t, tcl_vec));
            if (tcl_en) {
                uint8_t *dst_vec = dst_u + offsetof(rvk_r200_ubo_t, tcl_vec);
                int      pvs_en  = !!(dev->r200.se_vap_cntl & R200_VAP_PROG_VTX_SHADER_ENABLE);
                if (pvs_en) {
                    /* Partial PVS 1.1 UBO copy: skip tcl_scl (never read) and copy only active
                       instructions, referenced parameters, and UCPs (if enabled). */
                    uint32_t pvs1       = dev->r200.vap_pvs_cntl_1;
                    uint32_t pvs2       = dev->r200.vap_pvs_cntl_2;
                    uint32_t prog_start = pvs1 & 0x3ffu;
                    uint32_t prog_end   = (pvs1 >> 20) & 0x3ffu;
                    if (prog_end > 127u)
                        prog_end = 127u;
                    if (vk->pvs_scan_gen != dev->r3d.pvs_code_gen || vk->pvs_scan_pvs1 != pvs1) {
                        int max_pidx = -1;
                        int has_rel  = 0;
                        for (uint32_t pc = prog_start; pc <= prog_end; pc++) {
                            uint32_t va = (pc < 64u) ? (0x80u + pc) : (0x180u + (pc - 64u));
                            for (int si = 1; si <= 3; si++) {
                                uint32_t sw = dev->r200.tcl_vec[va][si];
                                if ((sw & 0x0fu) == 2u) {
                                    if (sw & 0x10u) {
                                        has_rel = 1;
                                    } else {
                                        int pidx = (int) ((sw >> 5) & 0xffu);
                                        if (pidx > max_pidx)
                                            max_pidx = pidx;
                                    }
                                }
                            }
                        }
                        vk->pvs_scan_gen      = dev->r3d.pvs_code_gen;
                        vk->pvs_scan_pvs1     = pvs1;
                        vk->pvs_scan_max_pidx = max_pidx;
                        vk->pvs_scan_has_rel  = has_rel;
                    }
                    if (prog_start <= prog_end) {
                        if (prog_start < 64u) {
                            uint32_t lo_e = (prog_end < 63u) ? prog_end : 63u;
                            uint32_t va   = 0x80u + prog_start;
                            rvk_copy_wc(dst_vec + va * 16u, dev->r200.tcl_vec[va], (lo_e - prog_start + 1u) * 16u);
                        }
                        if (prog_end >= 64u) {
                            uint32_t hi_s = (prog_start > 64u) ? prog_start : 64u;
                            uint32_t va   = 0x180u + (hi_s - 64u);
                            rvk_copy_wc(dst_vec + va * 16u, dev->r200.tcl_vec[va], (prog_end - hi_s + 1u) * 16u);
                        }
                    }
                    if (vk->pvs_scan_has_rel) {
                        rvk_copy_wc(dst_vec, dev->r200.tcl_vec[0], 96u * 16u);
                        rvk_copy_wc(dst_vec + 0x100u * 16u, dev->r200.tcl_vec[0x100], 96u * 16u);
                    } else if (vk->pvs_scan_max_pidx >= 0) {
                        uint32_t param_off = pvs2 & 0x3ffu;
                        uint32_t param_cnt = (pvs2 >> 16) & 0x3ffu;
                        uint32_t max_i     = (param_cnt > (uint32_t) vk->pvs_scan_max_pidx)
                            ? param_cnt
                            : (uint32_t) vk->pvs_scan_max_pidx;
                        uint32_t p_end     = param_off + max_i;
                        if (p_end > 191u)
                            p_end = 191u;
                        if (param_off < 96u && param_off <= p_end) {
                            uint32_t lo_e = (p_end < 95u) ? p_end : 95u;
                            rvk_copy_wc(dst_vec + param_off * 16u, dev->r200.tcl_vec[param_off],
                                        (lo_e - param_off + 1u) * 16u);
                        }
                        if (p_end >= 96u && param_off <= p_end) {
                            uint32_t hi_s = (param_off > 96u) ? param_off : 96u;
                            uint32_t va   = 0x100u + (hi_s - 96u);
                            rvk_copy_wc(dst_vec + va * 16u, dev->r200.tcl_vec[va],
                                        (p_end - hi_s + 1u) * 16u);
                        }
                    }
                    if (dev->r200.tcl_ucp_vert_blend_ctl & 0xfcu)
                        rvk_copy_wc(dst_vec + 0x60u * 16u, dev->r200.tcl_vec[0x60], 6u * 16u);
                } else {
                    int lit     = !!(dev->r200.tcl_light_model_ctl[0] & 1u);
                    int ucp_en  = !!(dev->r200.tcl_ucp_vert_blend_ctl & 0xfcu);
                    int fog_en  = !!(dev->r200.tcl_ucp_vert_blend_ctl & 0x300u);
                    int skin    = (((dev->r200.se_vtx_fmt_0 >> 2) & 7u) != 0u);
                    int tex_mat = !!(dev->r200.tcl_tex_proc_ctl[0] & 0x3f3fu);
                    if (!lit && !skin && !tex_mat) {
                        /* Unlit fixed-function TCL: only copy the active MV0, IT0, MVP0, PROJ (0xb8),
                           optional fog vector (0x5d), and optional UCPs (0x60..0x65) instead of 2.4-8.4 KB. */
                        uint32_t b0 = 0x80u + (dev->r200.tcl_matrix_sel[0] & 0x7fu) * 4u;
                        uint32_t b1 = 0x80u + (dev->r200.tcl_matrix_sel[1] & 0x7fu) * 4u;
                        uint32_t b2 = 0x80u + (dev->r200.tcl_matrix_sel[2] & 0x7fu) * 4u;
                        if (b0 + 4u > R200_VS_VEC_COUNT) b0 = 0x80u;
                        if (b1 + 4u > R200_VS_VEC_COUNT) b1 = 0x80u;
                        if (b2 + 4u > R200_VS_VEC_COUNT) b2 = 0x80u;
                        rvk_copy_wc(dst_vec + b0 * 16u, dev->r200.tcl_vec[b0], 64u);
                        if (b1 != b0)
                            rvk_copy_wc(dst_vec + b1 * 16u, dev->r200.tcl_vec[b1], 64u);
                        if (b2 != b0 && b2 != b1)
                            rvk_copy_wc(dst_vec + b2 * 16u, dev->r200.tcl_vec[b2], 64u);
                        if (0xb8u != b0 && 0xb8u != b1 && 0xb8u != b2)
                            rvk_copy_wc(dst_vec + 0xb8u * 16u, dev->r200.tcl_vec[0xb8], 64u);
                        if (fog_en)
                            rvk_copy_wc(dst_vec + 0x5du * 16u, dev->r200.tcl_vec[0x5d], 16u);
                        if (ucp_en)
                            rvk_copy_wc(dst_vec + 0x60u * 16u, dev->r200.tcl_vec[0x60], 6u * 16u);
                    } else {
                        /* Lit / skinning / tex-matrix FF TCL: copy active vector range [0x28 .. max_end]. */
                        uint32_t vstart = (lit || ucp_en || fog_en) ? 0x28u : 0x80u;
                        uint32_t vend   = (dev->r200.se_vtx_fmt_0 & (1u << 5)) ? R200_VS_VEC_COUNT : 0xc0u;
                        if (vend < R200_VS_VEC_COUNT) {
                            for (int mi = 0; mi < 5; mi++) {
                                uint32_t ms = dev->r200.tcl_matrix_sel[mi];
                                for (int s = 0; s < 4; s++) {
                                    uint32_t e = 0x80u + ((ms >> (s * 8)) & 0x7fu) * 4u + 4u;
                                    if (e <= R200_VS_VEC_COUNT && e > vend)
                                        vend = e;
                                }
                            }
                        }
                        rvk_copy_wc(dst_vec + vstart * 16u, dev->r200.tcl_vec[vstart], (vend - vstart) * 16u);
                        if (lit) {
                            uint8_t *dst_scl = dst_u + offsetof(rvk_r200_ubo_t, tcl_scl);
                            rvk_copy_wc(dst_scl, dev->r200.tcl_scl, 0x30u * sizeof(float));
                            rvk_copy_wc(dst_scl + 0x100u * sizeof(float), &dev->r200.tcl_scl[0x100], 2u * sizeof(float));
                        }
                    }
                }
            }
            if ((dev->r3d.pp_cntl & RADEON_FOG_ENABLE) && (dev->r3d.pp_fog_color & (1u << 24))) {
                float fp[4] = {
                    rvk_u32_to_f32(dev->r3d.se_fog_w_scale),
                    rvk_u32_to_f32(dev->r3d.se_fog_w_offset),
                    0.0f, 0.0f
                };
                rvk_copy_wc(dst_u + offsetof(rvk_r200_ubo_t, fog_params), fp, sizeof(fp));
                rvk_copy_wc(dst_u + offsetof(rvk_r200_ubo_t, fog_table), dev->r3d.fog_table,
                            sizeof(dev->r3d.fog_table));
            }

            vk->ubo_used        += vk->ubo_stride;
            vk->has_last_ubo     = 1;
            vk->last_ubo_gen     = dev->r3d.ubo_gen;
            vk->last_ubo_tcl_en  = tcl_en;
            vk->last_ubo_rt_w    = vk->rt_w;
            vk->last_ubo_rt_h    = vk->rt_h;
            for (int s = 0; s < 6; s++) {
                vk->last_ubo_tex_w[s]     = tex_w[s];
                vk->last_ubo_tex_h[s]     = tex_h[s];
                vk->last_ubo_tex_img_w[s] = tex_img_w[s];
                vk->last_ubo_tex_img_h[s] = tex_img_h[s];
            }
            vk->last_ubo_off = ubo_off;
        }
    } else if (vk->has_last_ubo
        && vk->last_ubo_gen == dev->r3d.ubo_gen
        && vk->last_ubo_tcl_en == tcl_en
        && vk->last_ubo_rt_w == vk->rt_w
        && vk->last_ubo_rt_h == vk->rt_h
        && vk->last_ubo_tex_w[0] == tex_w[0] && vk->last_ubo_tex_h[0] == tex_h[0]
        && vk->last_ubo_tex_w[1] == tex_w[1] && vk->last_ubo_tex_h[1] == tex_h[1]
        && vk->last_ubo_tex_w[2] == tex_w[2] && vk->last_ubo_tex_h[2] == tex_h[2]
        && vk->last_ubo_tex_img_w[0] == tex_img_w[0] && vk->last_ubo_tex_img_h[0] == tex_img_h[0]
        && vk->last_ubo_tex_img_w[1] == tex_img_w[1] && vk->last_ubo_tex_img_h[1] == tex_img_h[1]
        && vk->last_ubo_tex_img_w[2] == tex_img_w[2] && vk->last_ubo_tex_img_h[2] == tex_img_h[2]) {
        ubo_off = vk->last_ubo_off;
    } else {
        ubo_off = vk->ubo_used;
        /* Assemble UBO in cached stack memory, then burst-copy sequentially to WC/ReBAR GPU memory. */
        rvk_ubo_t tmp;
        rvk_ubo_t *u = &tmp;

        u->rt_size[0] = (float) vk->rt_w;
        u->rt_size[1] = (float) vk->rt_h;
        u->rt_size[2] = 1.0f / (float) vk->rt_w;
        u->rt_size[3] = 1.0f / (float) vk->rt_h;

        u->vport_scale[0] = rvk_u32_to_f32(dev->r3d.se_vport_xscale);
        u->vport_scale[1] = rvk_u32_to_f32(dev->r3d.se_vport_yscale);
        u->vport_scale[2] = rvk_u32_to_f32(dev->r3d.se_vport_zscale);
        u->vport_scale[3] = (float) (dev->r3d.re_pointsize & 0xffffu) / 16.0f;

        u->vport_offset[0] = rvk_u32_to_f32(dev->r3d.se_vport_xoffset);
        u->vport_offset[1] = rvk_u32_to_f32(dev->r3d.se_vport_yoffset);
        u->vport_offset[2] = rvk_u32_to_f32(dev->r3d.se_vport_zoffset);
        u->vport_offset[3] = 0.0f;

        u->flags[0] = (uint32_t) (tcl_en ? 1u : 0u);
        u->flags[1] = dev->r3d.se_cntl;
        u->flags[2] = dev->r3d.se_coord_fmt;
        u->flags[3] = dev->r3d.pp_cntl;

        u->pp_regs[0] = dev->r3d.pp_misc;
        u->pp_regs[1] = dev->r3d.pp_fog_color;
        u->pp_regs[2] = dev->r3d.re_solid_color;
        u->pp_regs[3] = dev->r3d.tcl_output_vtx_sel;

        u->tcl_ctl[0] = dev->r3d.tcl_matrix_select[0];
        u->tcl_ctl[1] = dev->r3d.tcl_matrix_select[1];
        u->tcl_ctl[2] = dev->r3d.tcl_ucp_vert_blend_ctl;
        u->tcl_ctl[3] = dev->r3d.tcl_texture_proc_ctl;

        u->tcl_light_ctl[0] = dev->r3d.tcl_light_model_ctl;
        u->tcl_light_ctl[1] = dev->r3d.tcl_per_light_ctl[0];
        u->tcl_light_ctl[2] = dev->r3d.tcl_per_light_ctl[1];
        u->tcl_light_ctl[3] = dev->r3d.tcl_per_light_ctl[2];

        u->tcl_light_ctl2[0] = dev->r3d.tcl_per_light_ctl[3];
        u->tcl_light_ctl2[1] = (dev->r3d.se_vtx_fmt >> RADEON_SE_VTX_FMT_BLND_SHIFT) & 7u;
        u->tcl_light_ctl2[2] = !!(dev->r3d.se_vtx_fmt & RADEON_SE_VTX_FMT_N0);
        u->tcl_light_ctl2[3] = !!(dev->r3d.se_vtx_fmt & (RADEON_SE_VTX_FMT_PKCOLOR | RADEON_SE_VTX_FMT_FPCOLOR));

        for (int s = 0; s < 3; s++) {
            u->txcblend[s] = dev->r3d.tex[s].cblend;
            u->txablend[s] = dev->r3d.tex[s].ablend;
            u->txformat[s] = dev->r3d.tex[s].format;

            uint32_t tf       = dev->r3d.tex[s].tfactor;
            u->tfactor[s][0]  = (float) ((tf >> 16) & 0xffu) * (1.0f / 255.0f);
            u->tfactor[s][1]  = (float) ((tf >> 8) & 0xffu) * (1.0f / 255.0f);
            u->tfactor[s][2]  = (float) (tf & 0xffu) * (1.0f / 255.0f);
            u->tfactor[s][3]  = (float) ((tf >> 24) & 0xffu) * (1.0f / 255.0f);
            u->tex_dims[s][0] = (tex_w[s] < tex_img_w[s]) ? ((float) tex_w[s] / (float) tex_img_w[s]) : 1.0f;
            u->tex_dims[s][1] = (tex_h[s] < tex_img_h[s]) ? ((float) tex_h[s] / (float) tex_img_h[s]) : 1.0f;
            u->tex_dims[s][2] = 1.0f / (float) tex_img_w[s];
            u->tex_dims[s][3] = 1.0f / (float) tex_img_h[s];
        }
        u->txcblend[3] = 0u;
        u->txablend[3] = 0u;
        u->txformat[3] = 0u;

        uint8_t *dst_u = (uint8_t *) vk->ubo.mapped + ubo_off;
        if (tcl_en) {
            if (dev->r3d.tcl_light_model_ctl & 1u) {
                memcpy(u->mat_emissive, dev->r3d.tcl_mat_emissive, sizeof(u->mat_emissive));
                memcpy(u->mat_ambient, dev->r3d.tcl_mat_ambient, sizeof(u->mat_ambient));
                memcpy(u->mat_diffuse, dev->r3d.tcl_mat_diffuse, sizeof(u->mat_diffuse));
                memcpy(u->mat_specular, dev->r3d.tcl_mat_specular, 3 * sizeof(float));
                u->mat_specular[3] = dev->r3d.tcl_shininess;

                /* Lit TCL: burst-copy header + materials + full TCL vec/scl via SSE2 WC stores. */
                rvk_copy_wc(dst_u, u, offsetof(rvk_ubo_t, tcl_vec));
                rvk_copy_wc(dst_u + offsetof(rvk_ubo_t, tcl_vec), dev->r3d.tcl_vec, sizeof(u->tcl_vec));
                rvk_copy_wc(dst_u + offsetof(rvk_ubo_t, tcl_scl), dev->r3d.tcl_scl, sizeof(u->tcl_scl));
            } else {
                /* Unlit TCL (common 3D track/world path): skip materials, 768 B lights, 256 B scalars,
                   and unused matrix slots above max_mat — cuts UBO WC traffic ~3x with zero shader changes! */
                rvk_copy_wc(dst_u, u, offsetof(rvk_ubo_t, mat_emissive));
                uint32_t ucp_b    = dev->r3d.tcl_ucp_vert_blend_ctl;
                int      skinning = ((ucp_b & (1u << 16)) != 0u) && (((ucp_b >> 12) & 7u) > 0u);
                int      tex_mat  = ((dev->r3d.tcl_texture_proc_ctl & 0x70u) != 0u);
                uint32_t mat_bytes;
                if (!skinning && !tex_mat) {
                    uint32_t m0 = dev->r3d.tcl_matrix_select[0] & 15u;
                    uint32_t m1 = (dev->r3d.tcl_matrix_select[0] >> 16) & 15u;
                    uint32_t m2 = dev->r3d.tcl_matrix_select[1] & 15u;
                    uint32_t mx = m0;
                    if (m1 > mx) mx = m1;
                    if (m2 > mx) mx = m2;
                    mat_bytes = (mx + 1u) * 64u;
                } else {
                    mat_bytes = 64u * 16u; /* all 16 matrices: tcl_vec[0..63] */
                }
                rvk_copy_wc(dst_u + offsetof(rvk_ubo_t, tcl_vec), dev->r3d.tcl_vec, mat_bytes);
                rvk_copy_wc(dst_u + offsetof(rvk_ubo_t, tcl_vec) + 112u * 16u,
                            dev->r3d.tcl_vec[112], 16u * 16u);
            }
        } else {
            rvk_copy_wc(dst_u, u, offsetof(rvk_ubo_t, mat_emissive));
        }
        if ((dev->r3d.pp_cntl & RADEON_FOG_ENABLE) && (dev->r3d.pp_fog_color & (1u << 24))) {
            float fp[4] = {
                rvk_u32_to_f32(dev->r3d.se_fog_w_scale),
                rvk_u32_to_f32(dev->r3d.se_fog_w_offset),
                0.0f, 0.0f
            };
            rvk_copy_wc(dst_u + offsetof(rvk_ubo_t, fog_params), fp, sizeof(fp));
            rvk_copy_wc(dst_u + offsetof(rvk_ubo_t, fog_table), dev->r3d.fog_table,
                        sizeof(dev->r3d.fog_table));
        }

        vk->ubo_used         += vk->ubo_stride;
        vk->has_last_ubo      = 1;
        vk->last_ubo_gen      = dev->r3d.ubo_gen;
        vk->last_ubo_tcl_en   = tcl_en;
        vk->last_ubo_rt_w     = vk->rt_w;
        vk->last_ubo_rt_h     = vk->rt_h;
        for (int s = 0; s < 3; s++) {
            vk->last_ubo_tex_w[s]     = tex_w[s];
            vk->last_ubo_tex_h[s]     = tex_h[s];
            vk->last_ubo_tex_img_w[s] = tex_img_w[s];
            vk->last_ubo_tex_img_h[s] = tex_img_h[s];
        }
        vk->last_ubo_off = ubo_off;
    }

    /* Direct VRAM vertices: bind persistent 1:1 GPU mirror (vk->vram_buf) with lazy 64 KB
       block sync via vram_block_gen -> ZERO per-frame ReBAR copies for static track/car VBs! */
    uint32_t       vb_off      = 0u;
    uint32_t       base_vtx    = 0u;
    uint8_t        use_vram_vb = 0u;
    uint8_t        vb_bind_off = 0u;
    const uint8_t *vram_base   = dev->svga.vram;
    uintptr_t      v_ptr       = (uintptr_t) verts;
    uintptr_t      vram_lo     = (uintptr_t) vram_base;
    uintptr_t      vram_hi     = vram_lo + (uintptr_t) dev->vram_size;
    if (vk->vram_buf.buf != VK_NULL_HANDLE && v_ptr >= vram_lo && v_ptr < vram_hi) {
        uint32_t vram_off = (uint32_t) (v_ptr - vram_lo);
        if ((uint64_t) vram_off + (uint64_t) vb_bytes <= (uint64_t) vk->vram_buf.size) {
            uint32_t b0 = (vram_off >> 16) & RADEON_VRAM_BLOCK_MASK;
            uint32_t b1 = ((vram_off + vb_bytes - 1u) >> 16) & RADEON_VRAM_BLOCK_MASK;
            int      ok = 1;
            for (uint32_t b = b0; b <= b1; b++) {
                uint32_t g = dev->r3d.vram_block_gen[b];
                if (vk->vram_synced_gen[b] != g) {
                    if (vk->vram_block_used_batch[b] < vk->batch_id
                        && (!vk->inflight || vk->vram_block_used_batch[b] != vk->inflight_batch_id)) {
                        uint32_t blk_off = b << 16;
                        uint32_t blk_len = (blk_off + 65536u <= vk->vram_buf.size)
                            ? 65536u : (vk->vram_buf.size - blk_off);
                        rvk_copy_wc((uint8_t *) vk->vram_buf.mapped + blk_off, vram_base + blk_off, blk_len);
                        vk->vram_synced_gen[b] = g;
                        vk->perf_vram_syncs++;
                    } else {
                        ok = 0;
                        break;
                    }
                }
            }
            if (ok) {
                for (uint32_t b = b0; b <= b1; b++)
                    vk->vram_block_used_batch[b] = vk->batch_id;
                uint32_t boff = (vtx_stride == 24u) ? (vram_off % 24u)
                    : ((vtx_stride == 36u) ? (vram_off % 36u)
                       : ((vtx_stride == 40u) ? (vram_off % 40u)
                          : ((vtx_stride == 48u) ? (vram_off % 48u) : (vram_off & (vtx_stride - 1u)))));
                base_vtx      = (vtx_stride == 24u) ? ((vram_off - boff) / 24u)
                    : ((vtx_stride == 36u) ? ((vram_off - boff) / 36u)
                       : ((vtx_stride == 40u) ? ((vram_off - boff) / 40u)
                          : ((vtx_stride == 48u) ? ((vram_off - boff) / 48u)
                             : ((vtx_stride == 16u) ? (vram_off >> 4)
                                : ((vtx_stride == 32u) ? (vram_off >> 5)
                                   : ((vtx_stride == 64u) ? (vram_off >> 6)
                                      : ((vtx_stride == 256u) ? (vram_off >> 8) : (vram_off >> 7))))))));
                use_vram_vb   = 1u;
                vb_bind_off   = (uint8_t) boff;
                vk->perf_vb_hits++;
            }
        }
    }
    if (!use_vram_vb) {
        vb_off          = rvk_align_vb(vk->vb_used, vtx_stride);
        uint8_t *vb_dst = (uint8_t *) vk->vb.mapped + vb_off;
        if ((const uint8_t *) verts != vb_dst)
            rvk_copy_wc(vb_dst, verts, vb_bytes);
        vk->vb_used = vb_off + vb_bytes;
        base_vtx    = (vtx_stride == 256u) ? (vb_off >> 8)
            : ((vtx_stride == 24u) ? (vb_off / 24u)
               : ((vtx_stride == 36u) ? (vb_off / 36u)
                  : ((vtx_stride == 40u) ? (vb_off / 40u)
                     : ((vtx_stride == 48u) ? (vb_off / 48u)
                        : ((vtx_stride == 16u) ? (vb_off >> 4)
                           : ((vtx_stride == 32u) ? (vb_off >> 5)
                              : ((vtx_stride == 64u) ? (vb_off >> 6) : (vb_off >> 7))))))));
    }

    uint32_t ib_off = vk->ib_used;
    if (num_indices > 0u) {
        rvk_copy_wc((uint8_t *) vk->ib.mapped + ib_off, indices, ib_bytes);
        vk->ib_used += ib_alloc;
    }

    /* On R100, PP_CNTL.SCISSOR_ENABLE (bit 1) enables RE_TOP_LEFT..RE_WIDTH_HEIGHT.
       On R200, RE_CNTL.SCISSOR_ENABLE (bit 1) enables RE_TOP_LEFT..RE_WIDTH_HEIGHT,
       and RE_AUX_SCISSOR_CNTL bits 28..30 enable aux scissors 0..2. */
    int32_t sx0 = 0;
    int32_t sy0 = 0;
    int32_t sx1 = (int32_t) vk->rt_w;
    int32_t sy1 = (int32_t) vk->rt_h;

    int scissor_on = dev->is_r200
        ? !!(dev->r200.re_cntl & R200_RE_SCISSOR_ENABLE)
        : !!(dev->r3d.pp_cntl & RADEON_SCISSOR_ENABLE);

    if (scissor_on && dev->r3d.re_width_height != 0u) {
        int32_t rx0 = (int32_t) (dev->r3d.re_top_left & 0x7ffu);
        int32_t ry0 = (int32_t) ((dev->r3d.re_top_left >> 16) & 0x7ffu);
        int32_t rx1 = (int32_t) (dev->r3d.re_width_height & 0x7ffu) + 1;
        int32_t ry1 = (int32_t) ((dev->r3d.re_width_height >> 16) & 0x7ffu) + 1;
        if (rx0 > sx0) sx0 = rx0;
        if (ry0 > sy0) sy0 = ry0;
        if (rx1 < sx1) sx1 = rx1;
        if (ry1 < sy1) sy1 = ry1;
    }
    if (dev->is_r200) {
        /* R200 aux scissors 0..2 are gated independently by RE_AUX_SCISSOR_CNTL bits 28..30
           (e.g. Catalyst D3D9 SetScissorRect sets RE_AUX_SCISSOR_CNTL without RE_CNTL.SCISSOR_ENABLE). */
        for (int sc_i = 0; sc_i < 3; sc_i++) {
            if ((dev->r200.re_aux_scissor_cntl & (R200_SCISSOR_ENABLE_0 << sc_i))
                && !(dev->r200.re_aux_scissor_cntl & (1u << (24u + (uint32_t) sc_i)))
                && dev->r200.re_scissor_br[sc_i] != 0u) {
                int32_t cx0 = (int32_t) (dev->r200.re_scissor_tl[sc_i] & 0x7ffu);
                int32_t cy0 = (int32_t) ((dev->r200.re_scissor_tl[sc_i] >> 16) & 0x7ffu);
                int32_t cx1 = (int32_t) (dev->r200.re_scissor_br[sc_i] & 0x7ffu) + 1;
                int32_t cy1 = (int32_t) ((dev->r200.re_scissor_br[sc_i] >> 16) & 0x7ffu) + 1;
                if (cx0 > sx0) sx0 = cx0;
                if (cy0 > sy0) sy0 = cy0;
                if (cx1 < sx1) sx1 = cx1;
                if (cy1 < sy1) sy1 = cy1;
            }
        }
    } else if (scissor_on && dev->r3d.re_scissor_br != 0u) {
        int32_t cx0 = (int32_t) (dev->r3d.re_scissor_tl & 0x7ffu);
        int32_t cy0 = (int32_t) ((dev->r3d.re_scissor_tl >> 16) & 0x7ffu);
        int32_t cx1 = (int32_t) (dev->r3d.re_scissor_br & 0x7ffu) + 1;
        int32_t cy1 = (int32_t) ((dev->r3d.re_scissor_br >> 16) & 0x7ffu) + 1;
        if (cx0 > sx0) sx0 = cx0;
        if (cy0 > sy0) sy0 = cy0;
        if (cx1 < sx1) sx1 = cx1;
        if (cy1 < sy1) sy1 = cy1;
    }

    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    if (sx0 > (int32_t) vk->rt_w) sx0 = (int32_t) vk->rt_w;
    if (sy0 > (int32_t) vk->rt_h) sy0 = (int32_t) vk->rt_h;
    if (sx1 < sx0) sx1 = sx0;
    if (sy1 < sy0) sy1 = sy0;

    VkRect2D sc;
    sc.offset.x      = sx0;
    sc.offset.y      = sy0;
    sc.extent.width  = (uint32_t) (sx1 - sx0);
    sc.extent.height = (uint32_t) (sy1 - sy0);

    rvk_draw_cmd_t *dc = &vk->draws[vk->num_draws++];
    dc->pipe           = pipe;
    dc->ubo_offset     = ubo_off;
    int n_tu           = dev->is_r200 ? 6 : 3;
    for (int i = 0; i < n_tu; i++) {
        dc->tex_view[i]     = tex_views[i];
        dc->tex_sampler[i]  = tex_samplers[i];
        dc->cube_view[i]    = cube_views[i];
        dc->cube_sampler[i] = cube_samplers[i];
    }
    dc->scissor       = sc;
    dc->vtx_off       = (int32_t) base_vtx - vtx_bias;
    dc->ib_offset     = ib_off;
    dc->num_verts     = num_verts;
    dc->num_indices   = num_indices;
    dc->bias_const    = rvk_u32_to_f32(dev->r3d.se_zbias_constant);
    dc->bias_slope    = rvk_u32_to_f32(dev->r3d.se_zbias_factor);
    uint32_t bc       = dev->is_r200 ? dev->r200.rb3d_blendcolor : 0u;
    dc->blend_const[0] = (float) ((bc >> 16) & 0xffu) * (1.0f / 255.0f);
    dc->blend_const[1] = (float) ((bc >> 8) & 0xffu) * (1.0f / 255.0f);
    dc->blend_const[2] = (float) (bc & 0xffu) * (1.0f / 255.0f);
    dc->blend_const[3] = (float) ((bc >> 24) & 0xffu) * (1.0f / 255.0f);
    dc->stencil_ref   = dev->r3d.rb3d_stencilrefmask & 0xffu;
    dc->stencil_mask  = (dev->r3d.rb3d_stencilrefmask >> 16) & 0xffu;
    dc->stencil_wmask = (dev->r3d.rb3d_stencilrefmask >> 24) & 0xffu;
    dc->use_vram_vb   = use_vram_vb;
    dc->vb_bind_off   = vb_bind_off;
    if (radeon_do_log) {
        uint64_t elapsed = rvk_now_us() - t_draw0;
        uint64_t nested  = vk->perf_flush_nested_us - t_flush0;
        if (elapsed > nested)
            vk->perf_draw_us += elapsed - nested;
    }
}

static void
rvk_reset_ring_for_slot(radeon_vk_t *vk, uint32_t slot)
{
    vk->cur_slot          = slot;
    vk->cmd_pool          = vk->cmd_pools[slot];
    vk->cmd_buf           = vk->cmd_bufs[slot];
    vk->fence             = vk->fences[slot];
    uint32_t vb_half      = vk->vb.size >> 1;
    uint32_t ib_half      = vk->ib.size >> 1;
    uint32_t ubo_half     = (vk->ubo.size >> 1) - ((vk->ubo.size >> 1) % vk->ubo_stride);
    uint32_t tex_half     = vk->tex_staging.size >> 1;
    vk->vb_used           = slot ? vb_half : RVK_VB_DEF_BYTES;
    vk->vb_limit          = slot ? vk->vb.size : vb_half;
    vk->ib_used           = slot ? ib_half : 0u;
    vk->ib_limit          = slot ? vk->ib.size : ib_half;
    vk->ubo_used          = slot ? ubo_half : 0u;
    vk->ubo_limit         = slot ? vk->ubo.size : ubo_half;
    vk->tex_staging_used  = slot ? tex_half : 0u;
    vk->tex_staging_limit = slot ? vk->tex_staging.size : tex_half;
    vk->has_last_ubo      = 0;
    memset(vk->last_tex_valid, 0, sizeof(vk->last_tex_valid));
}

void
radeon_vk_materialize_direct_fb_slot(radeon_t *dev, int slot)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || slot < 0 || slot > 1)
        return;
    radeon_direct_fb_t *dfb = &dev->r3d.direct_fb[slot];
    if (!dfb->valid)
        return;
    if (dev->scan_busy && dev->scan_dfb_slot == slot) {
        radeon_display_scanout_wait(dev);
        dev->scan_frame_active = 0;
    }

    uint32_t w               = dfb->w;
    uint32_t h               = dfb->h;
    uint32_t mc              = dfb->mc;
    uint32_t p_px            = dfb->stride >> 2;
    uint64_t dfb_gen         = vk->dfb_render_gen[slot];
    dfb->valid               = 0;
    vk->dfb_render_gen[slot] = 0u;

    uint64_t t_rb0 = radeon_do_log ? rvk_now_us() : 0u;
    rvk_readback_color_to_vram(dev, (uint32_t) slot, w, h, mc, p_px, RADEON_COLOR_FORMAT_ARGB8888);
    if (radeon_do_log)
        vk->perf_rb_us += rvk_now_us() - t_rb0;

    rvk_save_cur_rt(vk);
    for (int i = 0; i < (int) RVK_MAX_RT_SLOTS; i++) {
        if (vk->rt_slots[i].gpu_color_valid && vk->rt_slots[i].gpu_color_off == mc
            && vk->rt_slots[i].render_gen == dfb_gen) {
            vk->rt_slots[i].vram_dirty = 0;
            rvk_mark_rt_dirty_bit(vk, i, 0);
            if (i == vk->cur_rt_idx)
                vk->vram_dirty = 0;
        }
    }
}

void
radeon_vk_materialize_direct_fb(radeon_t *dev)
{
    radeon_vk_materialize_direct_fb_slot(dev, 0);
    radeon_vk_materialize_direct_fb_slot(dev, 1);
}

/* ------------------------------------------------------------------ */
/* Background Vulkan Command Buffer Record + Submit Worker Thread.     */
/* ------------------------------------------------------------------ */
static void
rvk_worker_ensure_cmdbuf_begin(radeon_vk_t *vk, uint32_t slot)
{
    if (vk->w_cmd_recording[slot])
        return;
    vk->vkResetCommandPool(vk->device, vk->cmd_pools[slot], 0);
    if (vk->dset_dirty[slot]) {
        vk->vkResetDescriptorPool(vk->device, vk->desc_pools[slot], 0);
        memset(vk->dset_cache[slot], 0, sizeof(vk->dset_cache[slot]));
        __atomic_store_n(&vk->desc_sets_used[slot], 0u, __ATOMIC_RELEASE);
        vk->dset_dirty[slot] = 0;
    }
    VkCommandBufferBeginInfo cbi = { 0 };
    cbi.sType                    = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbi.flags                    = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk->vkBeginCommandBuffer(vk->cmd_bufs[slot], &cbi);
    vk->w_cmd_recording[slot] = 1;
}

static void
rvk_worker_submit(radeon_vk_t *vk, uint32_t slot)
{
    if (!vk->w_cmd_recording[slot]) {
        vk->last_submit_result[slot] = VK_ERROR_UNKNOWN;
        return;
    }

    VkCommandBuffer cmd = vk->cmd_bufs[slot];
    vk->vkEndCommandBuffer(cmd);

    uint64_t t_vk0 = radeon_do_log ? rvk_now_us() : 0u;
    vk->vkResetFences(vk->device, 1, &vk->fences[slot]);
    VkSubmitInfo si       = { 0 };
    si.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers    = &cmd;
    VkResult sr           = vk->vkQueueSubmit(vk->queue, 1, &si, vk->fences[slot]);
    if (radeon_do_log)
        __atomic_fetch_add(&vk->perf_wvk_us, rvk_now_us() - t_vk0, __ATOMIC_RELAXED);

    vk->last_submit_result[slot] = sr;
    vk->w_cmd_recording[slot]    = 0;
    if (vk->desc_sets_used[slot] >= (RVK_MAX_DESC_SETS * 3u) / 4u)
        vk->dset_dirty[slot] = 1;
}

static void
rvk_worker_record_tex_uploads(radeon_vk_t *vk, VkCommandBuffer cmd,
                              const rvk_pass_buf_t *pb, uint32_t num_tex_uploads)
{
    for (uint32_t i = 0; i < num_tex_uploads; i++) {
        const rvk_tex_upload_t *up          = &pb->tex_uploads[i];
        VkImageMemoryBarrier    bar         = { 0 };
        bar.sType                           = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bar.oldLayout                       = up->preserve_dst ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        bar.newLayout                       = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        bar.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
        bar.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
        bar.image                           = up->image;
        bar.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
        bar.subresourceRange.baseMipLevel   = up->mip_level;
        bar.subresourceRange.levelCount     = 1;
        bar.subresourceRange.baseArrayLayer = up->array_layer;
        bar.subresourceRange.layerCount     = 1;
        bar.srcAccessMask                   = up->preserve_dst ? (VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT) : 0;
        bar.dstAccessMask                   = VK_ACCESS_TRANSFER_WRITE_BIT;
        vk->vkCmdPipelineBarrier(cmd,
                                 up->preserve_dst ? (VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT)
                                                  : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &bar);

        if (up->src_img != VK_NULL_HANDLE) {
            rvk_img_barrier(vk, cmd, up->src_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                            VK_ACCESS_TRANSFER_READ_BIT,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT);

            VkImageCopy ic                   = { 0 };
            ic.srcSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
            ic.srcSubresource.layerCount     = 1;
            ic.srcOffset.x                   = up->src_x;
            ic.srcOffset.y                   = up->src_y;
            ic.dstSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
            ic.dstSubresource.mipLevel       = up->mip_level;
            ic.dstSubresource.baseArrayLayer = up->array_layer;
            ic.dstSubresource.layerCount     = 1;
            ic.dstOffset.x                   = up->dst_x;
            ic.dstOffset.y                   = up->dst_y;
            ic.extent.width                  = up->w;
            ic.extent.height                 = up->h;
            ic.extent.depth                  = 1;
            vk->vkCmdCopyImage(cmd, up->src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               up->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);

            rvk_img_barrier(vk, cmd, up->src_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        } else {
            VkBufferImageCopy reg               = { 0 };
            reg.bufferOffset                    = up->staging_offset;
            reg.imageSubresource.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
            reg.imageSubresource.mipLevel       = up->mip_level;
            reg.imageSubresource.baseArrayLayer = up->array_layer;
            reg.imageSubresource.layerCount     = 1;
            reg.imageExtent.width               = up->w;
            reg.imageExtent.height              = up->h;
            reg.imageExtent.depth               = 1;
            vk->vkCmdCopyBufferToImage(cmd, vk->tex_staging.buf, up->image,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
        }

        bar.oldLayout     = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        bar.newLayout     = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &bar);
    }
}

static void
rvk_worker_record_pass(radeon_vk_t *vk, const rvk_job_t *job)
{
    uint32_t        slot = job->slot;
    uint32_t        w    = job->w;
    uint32_t        h    = job->h;
    rvk_pass_buf_t *pb   = &vk->pass_bufs[job->pass_buf_idx];

    uint64_t t_rec0 = radeon_do_log ? rvk_now_us() : 0u;
    rvk_worker_ensure_cmdbuf_begin(vk, slot);
    VkCommandBuffer cmd = vk->cmd_bufs[slot];

    /* 2a. Pending texture uploads */
    rvk_worker_record_tex_uploads(vk, cmd, pb, job->num_tex_uploads);

    /* 2b. Prepare RT color & depth images */
    VkBufferImageCopy creg           = { 0 };
    creg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    creg.imageSubresource.layerCount = 1;
    creg.imageExtent.width           = w;
    creg.imageExtent.height          = h;
    creg.imageExtent.depth           = 1;

    if (job->use_fc_color) {
        VkImageSubresourceRange crng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        rvk_img_barrier(vk, cmd, job->color_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        0, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vk->vkCmdClearColorImage(cmd, job->color_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 &job->clear_color, 1, &crng);
        rvk_img_barrier(vk, cmd, job->color_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    } else if (job->need_color_upload) {
        rvk_img_barrier(vk, cmd, job->color_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        0, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vk->vkCmdCopyBufferToImage(cmd, vk->rt_color_staging[slot].buf, job->color_img,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &creg);
        rvk_img_barrier(vk, cmd, job->color_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    } else {
        rvk_img_barrier(vk, cmd, job->color_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_ACCESS_SHADER_READ_BIT,
                        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    }

    VkImageAspectFlags ds_aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (job->use_fc_depth) {
        VkImageSubresourceRange drng = { ds_aspect, 0, 1, 0, 1 };
        rvk_img_barrier(vk, cmd, job->depth_img, ds_aspect, 1,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        0, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vk->vkCmdClearDepthStencilImage(cmd, job->depth_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        &job->clear_ds, 1, &drng);
        rvk_img_barrier(vk, cmd, job->depth_img, ds_aspect, 1,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT);
    } else if (job->depth_copy_src != VK_NULL_HANDLE) {
        rvk_img_barrier(vk, cmd, job->depth_copy_src, ds_aspect, 1,
                        VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        rvk_img_barrier(vk, cmd, job->depth_img, ds_aspect, 1,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        0, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageCopy dc                   = { 0 };
        dc.srcSubresource.aspectMask     = ds_aspect;
        dc.srcSubresource.layerCount     = 1;
        dc.dstSubresource.aspectMask     = ds_aspect;
        dc.dstSubresource.layerCount     = 1;
        dc.extent.width                  = w;
        dc.extent.height                 = h;
        dc.extent.depth                  = 1;
        vk->vkCmdCopyImage(cmd, job->depth_copy_src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           job->depth_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &dc);
        rvk_img_barrier(vk, cmd, job->depth_copy_src, ds_aspect, 1,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                        VK_ACCESS_TRANSFER_READ_BIT,
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT);
        rvk_img_barrier(vk, cmd, job->depth_img, ds_aspect, 1,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT);
    } else if (job->need_depth_upload) {
        rvk_img_barrier(vk, cmd, job->depth_img, ds_aspect, 1,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        0, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

        VkBufferImageCopy dreg           = { 0 };
        dreg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        dreg.imageSubresource.layerCount = 1;
        dreg.imageExtent.width           = w;
        dreg.imageExtent.height          = h;
        dreg.imageExtent.depth           = 1;
        vk->vkCmdCopyBufferToImage(cmd, vk->rt_depth_staging.buf, job->depth_img,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &dreg);

        dreg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        vk->vkCmdCopyBufferToImage(cmd, vk->rt_stencil_staging.buf, job->depth_img,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &dreg);

        rvk_img_barrier(vk, cmd, job->depth_img, ds_aspect, 1,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT);
    } else if (job->clear_depth_init) {
        VkClearDepthStencilValue ds   = { 1.0f, 0u };
        VkImageSubresourceRange  drng = { ds_aspect, 0, 1, 0, 1 };
        rvk_img_barrier(vk, cmd, job->depth_img, ds_aspect, 1,
                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        0, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vk->vkCmdClearDepthStencilImage(cmd, job->depth_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        &ds, 1, &drng);
        rvk_img_barrier(vk, cmd, job->depth_img, ds_aspect, 1,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT);
    }

    /* 2c. Render Pass */
    VkRenderPassBeginInfo rpbi    = { 0 };
    rpbi.sType                    = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass               = vk->render_pass;
    rpbi.framebuffer              = job->fb;
    rpbi.renderArea.extent.width  = w;
    rpbi.renderArea.extent.height = h;
    vk->vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp = { 0.0f, 0.0f, (float) w, (float) h, 0.0f, 1.0f };
    vk->vkCmdSetViewport(cmd, 0, 1, &vp);

    /* Bind shared streaming VB (binding 0 = per-vertex, binding 1 = static defaults) and 16-bit IB once per render pass! */
    VkBuffer     vbs[2]    = { vk->vb.buf, vk->vb.buf };
    VkDeviceSize vboffs[2] = { 0, 0 };
    vk->vkCmdBindVertexBuffers(cmd, 0, 2, vbs, vboffs);
    vk->vkCmdBindIndexBuffer(cmd, vk->ib.buf, 0, VK_INDEX_TYPE_UINT16);

    VkBuffer         last_vb       = vk->vb.buf;
    VkDeviceSize     last_vb_boff  = 0u;
    VkPipeline       last_pipe     = VK_NULL_HANDLE;
    VkDescriptorPool dpool         = vk->desc_pools[slot];
    rvk_dset_slot_t *dset_cache    = vk->dset_cache[slot];
    VkDescriptorSet  last_dset     = VK_NULL_HANDLE;
    VkImageView      last_dset_v[6]  = { 0 };
    VkSampler        last_dset_s[6]  = { 0 };
    VkImageView      last_dset_cv[6] = { 0 };
    VkSampler        last_dset_cs[6] = { 0 };
    int              is_r200       = vk->dev->is_r200;
    uint32_t         last_dyn_off  = UINT32_MAX;
    int              have_state    = 0;
    VkRect2D         last_scissor  = { { 0, 0 }, { 0, 0 } };
    float            last_bias_c   = 0.0f;
    float            last_bias_s   = 0.0f;
    float            last_bconst[4] = { -1.0f, -1.0f, -1.0f, -1.0f };
    uint32_t         last_st_ref   = 0u;
    uint32_t         last_st_mask  = 0u;
    uint32_t         last_st_wmask = 0u;

    for (uint32_t i = 0; i < job->num_draws; i++) {
        const rvk_draw_cmd_t *dc = &pb->draws[i];

        if (dc->pipe != last_pipe) {
            vk->vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dc->pipe);
            last_pipe = dc->pipe;
        }

        /* 1-entry MRU descriptor-set fast path before hashing & probing dset_cache */
        VkDescriptorSet dset = VK_NULL_HANDLE;
        int             mru  = 0;
        if (last_dset != VK_NULL_HANDLE) {
            if (!is_r200) {
                mru = (dc->tex_view[0] == last_dset_v[0] && dc->tex_view[1] == last_dset_v[1]
                       && dc->tex_view[2] == last_dset_v[2] && dc->tex_sampler[0] == last_dset_s[0]
                       && dc->tex_sampler[1] == last_dset_s[1] && dc->tex_sampler[2] == last_dset_s[2]);
            } else {
                mru = (memcmp(dc->tex_view, last_dset_v, sizeof(last_dset_v)) == 0
                       && memcmp(dc->tex_sampler, last_dset_s, sizeof(last_dset_s)) == 0
                       && memcmp(dc->cube_view, last_dset_cv, sizeof(last_dset_cv)) == 0
                       && memcmp(dc->cube_sampler, last_dset_cs, sizeof(last_dset_cs)) == 0);
            }
        }
        if (mru) {
            dset = last_dset;
        } else {
            uint64_t h = 0u;
            if (!is_r200) {
                h = (uint64_t) (uintptr_t) dc->tex_view[0] * 11400714819323198485ull
                  ^ (uint64_t) (uintptr_t) dc->tex_view[1] * 14029467366897019727ull
                  ^ (uint64_t) (uintptr_t) dc->tex_view[2] * 1609587929392839161ull
                  ^ (uint64_t) (uintptr_t) dc->tex_sampler[0] * 9650029242287828579ull
                  ^ (uint64_t) (uintptr_t) dc->tex_sampler[1] * 2870177450012600261ull
                  ^ (uint64_t) (uintptr_t) dc->tex_sampler[2] * 11400714819323198485ull;
            } else {
                for (int u = 0; u < 6; u++) {
                    h = (h * 1099511628211ull) ^ (uint64_t) (uintptr_t) dc->tex_view[u];
                    h = (h * 1099511628211ull) ^ (uint64_t) (uintptr_t) dc->tex_sampler[u];
                    h = (h * 1099511628211ull) ^ (uint64_t) (uintptr_t) dc->cube_view[u];
                    h = (h * 1099511628211ull) ^ (uint64_t) (uintptr_t) dc->cube_sampler[u];
                }
            }
            uint32_t dslot = (uint32_t) ((h ^ (h >> 32)) & (RVK_DSET_HASH_SIZE - 1u));
            int      hit   = 0;
            for (uint32_t p = 0; p < 16u; p++) {
                rvk_dset_slot_t *ds = &dset_cache[(dslot + p) & (RVK_DSET_HASH_SIZE - 1u)];
                if (ds->dset == VK_NULL_HANDLE) {
                    dslot = (dslot + p) & (RVK_DSET_HASH_SIZE - 1u);
                    break;
                }
                int eq = (!is_r200)
                    ? (ds->views[0] == dc->tex_view[0] && ds->views[1] == dc->tex_view[1]
                       && ds->views[2] == dc->tex_view[2] && ds->samplers[0] == dc->tex_sampler[0]
                       && ds->samplers[1] == dc->tex_sampler[1] && ds->samplers[2] == dc->tex_sampler[2])
                    : (memcmp(ds->views, dc->tex_view, sizeof(ds->views)) == 0
                       && memcmp(ds->samplers, dc->tex_sampler, sizeof(ds->samplers)) == 0
                       && memcmp(ds->cube_views, dc->cube_view, sizeof(ds->cube_views)) == 0
                       && memcmp(ds->cube_samplers, dc->cube_sampler, sizeof(ds->cube_samplers)) == 0);
                if (eq) {
                    dset = ds->dset;
                    hit  = 1;
                    break;
                }
            }

            if (!hit) {
                VkDescriptorSetAllocateInfo dsai = { 0 };
                dsai.sType                       = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                dsai.descriptorPool              = dpool;
                dsai.descriptorSetCount          = 1;
                dsai.pSetLayouts                 = &vk->desc_layout;

                if (vk->vkAllocateDescriptorSets(vk->device, &dsai, &dset) != VK_SUCCESS)
                    break;
                __atomic_store_n(&vk->desc_sets_used[slot], vk->desc_sets_used[slot] + 1u, __ATOMIC_RELEASE);

                VkDescriptorBufferInfo bi = { vk->ubo.buf, 0, is_r200 ? sizeof(rvk_r200_ubo_t) : sizeof(rvk_ubo_t) };
                VkDescriptorImageInfo  ii[6];
                VkDescriptorImageInfo  ci[6];
                int                    ntu = is_r200 ? 6 : 3;
                for (int u = 0; u < ntu; u++) {
                    ii[u].sampler     = dc->tex_sampler[u];
                    ii[u].imageView   = dc->tex_view[u];
                    ii[u].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    if (is_r200) {
                        ci[u].sampler     = dc->cube_sampler[u];
                        ci[u].imageView   = dc->cube_view[u];
                        ci[u].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    }
                }

                VkWriteDescriptorSet writes[3];
                memset(writes, 0, sizeof(writes));
                writes[0].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[0].dstSet          = dset;
                writes[0].dstBinding      = 0;
                writes[0].descriptorCount = 1;
                writes[0].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                writes[0].pBufferInfo     = &bi;

                writes[1].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[1].dstSet          = dset;
                writes[1].dstBinding      = 1;
                writes[1].descriptorCount = (uint32_t) ntu;
                writes[1].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[1].pImageInfo      = ii;

                if (is_r200) {
                    writes[2].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    writes[2].dstSet          = dset;
                    writes[2].dstBinding      = 2;
                    writes[2].descriptorCount = 6;
                    writes[2].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    writes[2].pImageInfo      = ci;
                }

                vk->vkUpdateDescriptorSets(vk->device, is_r200 ? 3u : 2u, writes, 0, NULL);

                dset_cache[dslot].dset = dset;
                for (int u = 0; u < ntu; u++) {
                    dset_cache[dslot].views[u]         = dc->tex_view[u];
                    dset_cache[dslot].samplers[u]      = dc->tex_sampler[u];
                    dset_cache[dslot].cube_views[u]    = dc->cube_view[u];
                    dset_cache[dslot].cube_samplers[u] = dc->cube_sampler[u];
                }
            }
            int ntu = is_r200 ? 6 : 3;
            for (int u = 0; u < ntu; u++) {
                last_dset_v[u]  = dc->tex_view[u];
                last_dset_s[u]  = dc->tex_sampler[u];
                last_dset_cv[u] = dc->cube_view[u];
                last_dset_cs[u] = dc->cube_sampler[u];
            }
        }

        uint32_t dyn_off = dc->ubo_offset;
        if (dset != last_dset || dyn_off != last_dyn_off) {
            vk->vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                        vk->pipe_layout, 0, 1, &dset, 1, &dyn_off);
            last_dset    = dset;
            last_dyn_off = dyn_off;
        }

        if (!have_state
            || dc->scissor.offset.x != last_scissor.offset.x
            || dc->scissor.offset.y != last_scissor.offset.y
            || dc->scissor.extent.width != last_scissor.extent.width
            || dc->scissor.extent.height != last_scissor.extent.height) {
            vk->vkCmdSetScissor(cmd, 0, 1, &dc->scissor);
            last_scissor = dc->scissor;
        }
        if (!have_state || dc->bias_const != last_bias_c || dc->bias_slope != last_bias_s) {
            vk->vkCmdSetDepthBias(cmd, dc->bias_const, 0.0f, dc->bias_slope);
            last_bias_c = dc->bias_const;
            last_bias_s = dc->bias_slope;
        }
        if (!have_state || memcmp(dc->blend_const, last_bconst, sizeof(last_bconst)) != 0) {
            vk->vkCmdSetBlendConstants(cmd, dc->blend_const);
            memcpy(last_bconst, dc->blend_const, sizeof(last_bconst));
        }
        if (!have_state || dc->stencil_ref != last_st_ref) {
            vk->vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, dc->stencil_ref);
            last_st_ref = dc->stencil_ref;
        }
        if (!have_state || dc->stencil_mask != last_st_mask) {
            vk->vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, dc->stencil_mask);
            last_st_mask = dc->stencil_mask;
        }
        if (!have_state || dc->stencil_wmask != last_st_wmask) {
            vk->vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, dc->stencil_wmask);
            last_st_wmask = dc->stencil_wmask;
        }
        have_state = 1;

        VkBuffer     want_vb      = dc->use_vram_vb ? vk->vram_buf.buf : vk->vb.buf;
        VkDeviceSize want_vb_boff = dc->use_vram_vb ? (VkDeviceSize) dc->vb_bind_off : 0u;
        if (want_vb != last_vb || want_vb_boff != last_vb_boff) {
            vk->vkCmdBindVertexBuffers(cmd, 0, 1, &want_vb, &want_vb_boff);
            last_vb      = want_vb;
            last_vb_boff = want_vb_boff;
        }

        if (dc->num_indices > 0u) {
            vk->vkCmdDrawIndexed(cmd, dc->num_indices, 1, dc->ib_offset >> 1, dc->vtx_off, 0);
        } else {
            vk->vkCmdDraw(cmd, dc->num_verts, 1, (uint32_t) dc->vtx_off, 0);
        }
    }

    vk->vkCmdEndRenderPass(cmd);

    /* 2d. Leave color_img in SHADER_READ_ONLY_OPTIMAL so offscreen RTs can be sampled on GPU. */
    if (job->do_readback) {
        rvk_img_barrier(vk, cmd, job->color_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vk->vkCmdCopyImageToBuffer(cmd, job->color_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   vk->rt_color_staging[slot].buf, 1, &creg);
        rvk_img_barrier(vk, cmd, job->color_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    } else {
        rvk_img_barrier(vk, cmd, job->color_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    }

    if (radeon_do_log)
        __atomic_fetch_add(&vk->perf_wrec_us, rvk_now_us() - t_rec0, __ATOMIC_RELAXED);

    if (job->do_submit)
        rvk_worker_submit(vk, slot);
}

static void
rvk_worker_exec_job(radeon_vk_t *vk, const rvk_job_t *job)
{
    switch (job->kind) {
        case RVK_JOB_PASS:
            rvk_worker_record_pass(vk, job);
            break;
        case RVK_JOB_SUBMIT_ONLY:
            rvk_worker_submit(vk, job->slot);
            break;
        case RVK_JOB_SYNC_SLOT: {
            uint32_t slot = job->slot;
            rvk_worker_ensure_cmdbuf_begin(vk, slot);
            VkCommandBuffer cmd = vk->cmd_bufs[slot];
            rvk_img_barrier(vk, cmd, job->color_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy creg           = { 0 };
            creg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            creg.imageSubresource.layerCount = 1;
            creg.imageExtent.width           = job->w;
            creg.imageExtent.height          = job->h;
            creg.imageExtent.depth           = 1;
            vk->vkCmdCopyImageToBuffer(cmd, job->color_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       vk->rt_color_staging[slot].buf, 1, &creg);
            rvk_img_barrier(vk, cmd, job->color_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            rvk_worker_submit(vk, slot);
            break;
        }
        case RVK_JOB_TEX_UPLOAD: {
            uint32_t              slot = job->slot;
            const rvk_pass_buf_t *pb   = &vk->pass_bufs[job->pass_buf_idx];
            rvk_worker_ensure_cmdbuf_begin(vk, slot);
            rvk_worker_record_tex_uploads(vk, vk->cmd_bufs[slot], pb, job->num_tex_uploads);
            if (job->do_submit)
                rvk_worker_submit(vk, slot);
            break;
        }
    }
}

static void
rvk_worker_main(void *param)
{
    radeon_vk_t *vk        = (radeon_vk_t *) param;
    int          samp_slot = cpusamp_register_thread("radeon_vk");

    for (;;) {
        uint64_t tail = __atomic_load_n(&vk->job_tail, __ATOMIC_RELAXED);
        uint64_t head = vk->job_head_cached;
        if (tail == head) {
            head                = __atomic_load_n(&vk->job_head, __ATOMIC_ACQUIRE);
            vk->job_head_cached = head;
        }
        if (tail == head) {
            if (__atomic_load_n(&vk->worker_stop, __ATOMIC_ACQUIRE))
                break;
            thread_reset_event(vk->worker_wake_ev);
            __atomic_store_n(&vk->worker_sleeping, 1, __ATOMIC_SEQ_CST);
            head                = __atomic_load_n(&vk->job_head, __ATOMIC_SEQ_CST);
            vk->job_head_cached = head;
            if (tail == head && !__atomic_load_n(&vk->worker_stop, __ATOMIC_SEQ_CST))
                thread_wait_event(vk->worker_wake_ev, 10);
            __atomic_store_n(&vk->worker_sleeping, 0, __ATOMIC_RELEASE);
            continue;
        }

        rvk_worker_exec_job(vk, &vk->job_ring[tail & (RVK_JOB_RING_SIZE - 1u)]);

        __atomic_store_n(&vk->job_tail, tail + 1u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&vk->worker_waiter, __ATOMIC_SEQ_CST))
            thread_set_event(vk->worker_done_ev);
    }

    cpusamp_unregister_thread(samp_slot);
}

static void
rvk_worker_wait_seq(radeon_vk_t *vk, uint64_t target_seq)
{
    if (!vk || !vk->worker_thread || target_seq == 0u)
        return;
    if (vk->job_tail_cached >= target_seq)
        return;
    uint64_t tail       = __atomic_load_n(&vk->job_tail, __ATOMIC_ACQUIRE);
    vk->job_tail_cached = tail;
    if (tail >= target_seq)
        return;
    /* Brief user-space spin to avoid Windows kernel event-wait jitter (~0.5-1 ms)
       when the worker is microseconds away from finishing the current pass. */
    for (int spin = 0; spin < 256; spin++) {
        tail = __atomic_load_n(&vk->job_tail, __ATOMIC_ACQUIRE);
        if (tail >= target_seq) {
            vk->job_tail_cached = tail;
            return;
        }
        plat_cpu_pause();
    }
    while ((tail = __atomic_load_n(&vk->job_tail, __ATOMIC_ACQUIRE)) < target_seq) {
        __atomic_store_n(&vk->worker_waiter, 0, __ATOMIC_RELAXED);
        thread_reset_event(vk->worker_done_ev);
        __atomic_store_n(&vk->worker_waiter, 1, __ATOMIC_SEQ_CST);
        tail = __atomic_load_n(&vk->job_tail, __ATOMIC_SEQ_CST);
        if (tail >= target_seq)
            break;
        thread_wait_event(vk->worker_done_ev, 1);
    }
    vk->job_tail_cached = tail;
    __atomic_store_n(&vk->worker_waiter, 0, __ATOMIC_RELEASE);
}

static void
rvk_worker_wait_idle(radeon_vk_t *vk)
{
    if (!vk || !vk->worker_thread)
        return;
    rvk_worker_wait_seq(vk, vk->job_head);
}

static uint64_t
rvk_worker_enqueue(radeon_vk_t *vk, const rvk_job_t *job)
{
    if (!vk->worker_thread) {
        rvk_worker_exec_job(vk, job);
        uint64_t seq        = ++vk->job_head;
        vk->job_tail        = seq;
        vk->job_tail_cached = seq;
        vk->job_head_cached = seq;
        return seq;
    }

    uint64_t head = vk->job_head;
    if (head - vk->job_tail_cached >= RVK_JOB_RING_SIZE) {
        vk->job_tail_cached = __atomic_load_n(&vk->job_tail, __ATOMIC_ACQUIRE);
        if (head - vk->job_tail_cached >= RVK_JOB_RING_SIZE)
            rvk_worker_wait_seq(vk, head - RVK_JOB_RING_SIZE + 1u);
    }

    vk->job_ring[head & (RVK_JOB_RING_SIZE - 1u)] = *job;
    uint64_t seq                                  = head + 1u;
    __atomic_store_n(&vk->job_head, seq, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&vk->worker_sleeping, __ATOMIC_SEQ_CST))
        thread_set_event(vk->worker_wake_ev);
    return seq;
}

static void
rvk_worker_destroy(radeon_vk_t *vk)
{
    if (!vk)
        return;
    if (vk->worker_thread != NULL) {
        rvk_worker_wait_idle(vk);
        __atomic_store_n(&vk->worker_stop, 1, __ATOMIC_SEQ_CST);
        thread_set_event(vk->worker_wake_ev);
        thread_wait(vk->worker_thread);
        vk->worker_thread = NULL;
    }
    if (vk->worker_wake_ev != NULL) {
        thread_destroy_event(vk->worker_wake_ev);
        vk->worker_wake_ev = NULL;
    }
    if (vk->worker_done_ev != NULL) {
        thread_destroy_event(vk->worker_done_ev);
        vk->worker_done_ev = NULL;
    }
    vk->worker_stop     = 0;
    vk->worker_sleeping = 0;
    vk->worker_waiter   = 0;
}

static void
rvk_finish_inflight(radeon_t *dev)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready || !vk->inflight)
        return;

    uint32_t slot  = vk->inflight_slot;
    uint64_t t_vk0 = radeon_do_log ? rvk_now_us() : 0u;
    rvk_worker_wait_seq(vk, vk->inflight_job_seq);
    if (vk->last_submit_result[slot] == VK_SUCCESS)
        vk->vkWaitForFences(vk->device, 1, &vk->fences[slot], VK_TRUE, UINT64_MAX);
    if (radeon_do_log)
        vk->perf_vk_us += rvk_now_us() - t_vk0;
    vk->inflight              = 0;
    vk->inflight_batch_id     = 0u;
    vk->inflight_job_seq      = 0u;
    dev->r3d.async_rb_pending = 0;

    if (vk->inflight_has_rb) {
        vk->inflight_has_rb = 0;
        uint32_t scanout_mc = radeon_mc_fb_start(dev) + radeon_mc_to_vram(dev, dev->display_base_addr + (dev->crtc_offset_latched & 0x07fffff8u));
        uint32_t rb_vram    = radeon_mc_to_vram(dev, vk->inflight_rb_mc);
        uint32_t rb_stride  = (vk->inflight_rb_pitch >= vk->inflight_rb_w ? vk->inflight_rb_pitch : vk->inflight_rb_w) * 4u;

        if (vk->inflight_rb_mc == scanout_mc
            && vk->inflight_rb_fmt == RADEON_COLOR_FORMAT_ARGB8888
            && rb_stride >= vk->inflight_rb_w * 4u
            && vk->inflight_rb_w >= (uint32_t) dev->svga.hdisp
            && vk->inflight_rb_h >= (uint32_t) dev->svga.dispend
            && rb_vram + vk->inflight_rb_h * rb_stride <= dev->vram_size
            && (dev->crtc_gen_cntl & RADEON_CRTC_EXT_DISP_EN)
            && dev->svga.bpp == 32) {
            /* Zero-copy direct scanout from HOST_CACHED rt_color_staging[slot]!
               Keep BOTH slots independently tracked in direct_fb[0..1] so mid-frame
               flips / fast-clears never expose stale svga->vram frames. */
            radeon_direct_fb_t *dfb = &dev->r3d.direct_fb[slot];
            dfb->valid              = 1;
            dfb->ptr                = (const uint32_t *) vk->rt_color_staging[slot].mapped;
            dfb->mc                 = vk->inflight_rb_mc;
            dfb->vram               = rb_vram;
            dfb->w                  = vk->inflight_rb_w;
            dfb->h                  = vk->inflight_rb_h;
            dfb->stride              = rb_stride;
            dfb->size                = vk->inflight_rb_h * rb_stride;
            vk->dfb_render_gen[slot] = vk->inflight_rb_gen;
            if (dev->r3d.direct_fb[slot ^ 1u].valid && dev->r3d.direct_fb[slot ^ 1u].mc == dfb->mc) {
                dev->r3d.direct_fb[slot ^ 1u].valid = 0;
                vk->dfb_render_gen[slot ^ 1u]       = 0u;
            }
            rvk_save_cur_rt(vk);
            for (int i = 0; i < (int) RVK_MAX_RT_SLOTS; i++) {
                if (vk->rt_slots[i].gpu_color_valid && vk->rt_slots[i].gpu_color_off == vk->inflight_rb_mc) {
                    vk->rt_slots[i].vram_dirty = 1;
                    rvk_mark_rt_dirty_bit(vk, i, 1);
                    if (i == vk->cur_rt_idx)
                        vk->vram_dirty = 1;
                }
            }
        } else {
            uint64_t t_rb0 = radeon_do_log ? rvk_now_us() : 0u;
            rvk_readback_color_to_vram(dev, slot, vk->inflight_rb_w, vk->inflight_rb_h,
                                       vk->inflight_rb_mc, vk->inflight_rb_pitch, vk->inflight_rb_fmt);
            if (radeon_do_log)
                vk->perf_rb_us += rvk_now_us() - t_rb0;
        }
    }
}

static void
rvk_flush_tex_uploads_only(radeon_t *dev, int do_submit, int async)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready || vk->num_tex_uploads == 0u)
        return;

    if (vk->inflight && do_submit)
        rvk_finish_inflight(dev);

    uint32_t  slot      = vk->cur_slot;
    uint32_t  cur_buf   = vk->cur_pass_buf;
    rvk_job_t job       = { 0 };
    job.kind            = RVK_JOB_TEX_UPLOAD;
    job.slot            = slot;
    job.pass_buf_idx    = (int) cur_buf;
    job.num_tex_uploads = vk->num_tex_uploads;
    job.do_submit       = do_submit;

    uint64_t seq                    = rvk_worker_enqueue(vk, &job);
    vk->pass_bufs[cur_buf].busy_seq = seq;
    uint32_t next_buf               = (cur_buf + 1u) & (RVK_DRAW_BUFS - 1u);
    if (vk->pass_bufs[next_buf].busy_seq != 0u)
        rvk_worker_wait_seq(vk, vk->pass_bufs[next_buf].busy_seq);
    vk->cur_pass_buf    = next_buf;
    vk->draws           = vk->pass_bufs[next_buf].draws;
    vk->tex_uploads     = vk->pass_bufs[next_buf].tex_uploads;
    vk->num_tex_uploads = 0u;

    if (!do_submit) {
        vk->cmd_recording = 1;
    } else if (async) {
        vk->perf_submits++;
        vk->cmd_recording     = 0;
        vk->inflight          = 1;
        vk->inflight_slot     = slot;
        vk->inflight_batch_id = vk->batch_id;
        vk->inflight_job_seq  = seq;
        vk->inflight_has_rb   = 0;
        rvk_reset_ring_for_slot(vk, slot ^ 1u);
        vk->batch_id++;
    } else {
        vk->perf_submits++;
        vk->cmd_recording = 0;
        uint64_t t_vk0    = radeon_do_log ? rvk_now_us() : 0u;
        rvk_worker_wait_seq(vk, seq);
        if (vk->last_submit_result[slot] == VK_SUCCESS)
            vk->vkWaitForFences(vk->device, 1, &vk->fences[slot], VK_TRUE, UINT64_MAX);
        if (radeon_do_log)
            vk->perf_vk_us += rvk_now_us() - t_vk0;
        vk->inflight_batch_id = 0u;
        rvk_reset_ring_for_slot(vk, slot);
        vk->batch_id++;
    }
}

static void
rvk_submit_cmdbuf_ex(radeon_t *dev, int async, int has_rb,
                     uint32_t rb_w, uint32_t rb_h, uint32_t rb_mc,
                     uint32_t rb_pitch, uint32_t rb_fmt)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready || (!vk->cmd_recording && !(vk->num_draws == 0u && vk->num_tex_uploads > 0u)))
        return;

    if (vk->num_draws == 0u && vk->num_tex_uploads > 0u)
        rvk_flush_tex_uploads_only(dev, 0, 0);

    int do_async = async && (vk->num_draws == 0u && vk->num_tex_uploads == 0u);
    /* At most 1 GPU submission in flight at a time so the alternate streaming half is always idle. */
    if (vk->inflight)
        rvk_finish_inflight(dev);

    uint32_t  slot   = vk->cur_slot;
    rvk_job_t job    = { 0 };
    job.kind         = RVK_JOB_SUBMIT_ONLY;
    job.slot         = slot;
    job.pass_buf_idx = -1;
    job.do_submit    = 1;
    uint64_t seq     = rvk_worker_enqueue(vk, &job);

    vk->perf_submits++;
    vk->cmd_recording = 0;

    if (do_async) {
        vk->inflight          = 1;
        vk->inflight_slot     = slot;
        vk->inflight_batch_id = vk->batch_id;
        vk->inflight_job_seq  = seq;
        vk->inflight_has_rb   = has_rb;
        vk->inflight_rb_w     = rb_w;
        vk->inflight_rb_h     = rb_h;
        vk->inflight_rb_mc    = rb_mc;
        vk->inflight_rb_pitch = rb_pitch;
        vk->inflight_rb_fmt   = rb_fmt;
        vk->inflight_rb_gen   = 0u;
        if (has_rb) {
            uint32_t cpp              = rvk_color_cpp(rb_fmt);
            uint32_t stride           = (rb_pitch >= rb_w ? rb_pitch : rb_w) * cpp;
            dev->r3d.async_rb_pending = 1;
            dev->r3d.async_rb_vram    = radeon_mc_to_vram(dev, rb_mc);
            dev->r3d.async_rb_size    = rb_h * stride;
        }
        rvk_reset_ring_for_slot(vk, slot ^ 1u);
        vk->batch_id++;
    } else {
        uint64_t t_vk0 = radeon_do_log ? rvk_now_us() : 0u;
        rvk_worker_wait_seq(vk, seq);
        if (vk->last_submit_result[slot] == VK_SUCCESS)
            vk->vkWaitForFences(vk->device, 1, &vk->fences[slot], VK_TRUE, UINT64_MAX);
        if (radeon_do_log)
            vk->perf_vk_us += rvk_now_us() - t_vk0;
        vk->inflight_batch_id = 0u;
        if (has_rb) {
            uint64_t t_rb0 = radeon_do_log ? rvk_now_us() : 0u;
            rvk_readback_color_to_vram(dev, slot, rb_w, rb_h, rb_mc, rb_pitch, rb_fmt);
            if (radeon_do_log)
                vk->perf_rb_us += rvk_now_us() - t_rb0;
        }
        if (vk->num_draws == 0u && vk->num_tex_uploads == 0u)
            rvk_reset_ring_for_slot(vk, slot);
        vk->batch_id++;
    }
}

static void
rvk_submit_cmdbuf(radeon_t *dev)
{
    rvk_submit_cmdbuf_ex(dev, 0, 0, 0, 0, 0, 0, 0);
}

static void
rvk_sync_slot_vram_ex(radeon_t *dev, int slot_idx, int async)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready || slot_idx < 0 || slot_idx >= (int) RVK_MAX_RT_SLOTS)
        return;
    rvk_rt_slot_t *s = &vk->rt_slots[slot_idx];
    if (s->pending_fc) {
        /* Materialize deferred per-slot 2D fast-clear directly to VRAM if read before any 3D draw. */
        uint32_t vbase = radeon_mc_to_vram(dev, s->gpu_color_off);
        uint32_t pitch = s->pending_fc_pitch ? s->pending_fc_pitch : (s->w * (uint32_t) s->pending_fc_bpp);
        int      bpp   = s->pending_fc_bpp;
        uint32_t clr   = s->pending_fc_val;
        for (uint32_t y = 0; y < s->h; y++) {
            uint32_t row = (vbase + y * pitch) & dev->vram_mask;
            if (row + s->w * (uint32_t) bpp <= dev->vram_size) {
                if (bpp == 4) {
                    uint32_t *p = (uint32_t *) (dev->svga.vram + row);
                    for (uint32_t x = 0; x < s->w; x++)
                        p[x] = clr;
                } else if (bpp == 2) {
                    uint16_t *p = (uint16_t *) (dev->svga.vram + row);
                    for (uint32_t x = 0; x < s->w; x++)
                        p[x] = (uint16_t) clr;
                } else if (bpp == 1) {
                    memset(dev->svga.vram + row, (int) (clr & 0xffu), s->w);
                }
            }
        }
        radeon_mark_vram_dirty_blocks(dev, vbase, pitch * s->h);
        s->pending_fc      = 0;
        s->vram_dirty      = 0;
        s->gpu_color_valid = 0;
        rvk_mark_rt_dirty_bit(vk, slot_idx, 0);
        rvk_mark_rt_live_bit(vk, slot_idx, 0);
        if (slot_idx == vk->cur_rt_idx) {
            vk->vram_dirty      = 0;
            vk->gpu_color_valid = 0;
        }
        return;
    }
    if (!s->vram_dirty || !s->gpu_color_valid || s->color_img == VK_NULL_HANDLE || s->w == 0u || s->h == 0u) {
        s->vram_dirty = 0;
        rvk_mark_rt_dirty_bit(vk, slot_idx, 0);
        if (slot_idx == vk->cur_rt_idx)
            vk->vram_dirty = 0;
        return;
    }

    uint64_t t_start = radeon_do_log ? rvk_now_us() : 0u;
    if (vk->num_draws == 0u && vk->num_tex_uploads > 0u)
        rvk_flush_tex_uploads_only(dev, 0, 0);
    if (vk->inflight)
        rvk_finish_inflight(dev);

    uint32_t slot      = vk->cur_slot;
    uint32_t rb_w      = s->w;
    uint32_t rb_h      = s->h;
    uint32_t rb_mc     = s->gpu_color_off;
    uint32_t rb_pitch  = s->gpu_color_pitch;
    uint32_t rb_fmt    = s->gpu_color_fmt;
    int      do_async  = async && (vk->num_draws == 0u && vk->num_tex_uploads == 0u);

    rvk_release_staging_slot(dev, slot);
    s->vram_dirty = 0;
    rvk_mark_rt_dirty_bit(vk, slot_idx, 0);
    if (slot_idx == vk->cur_rt_idx)
        vk->vram_dirty = 0;

    rvk_job_t job    = { 0 };
    job.kind         = RVK_JOB_SYNC_SLOT;
    job.slot         = slot;
    job.pass_buf_idx = -1;
    job.w            = rb_w;
    job.h            = rb_h;
    job.color_img    = s->color_img;
    job.do_readback  = 1;
    job.do_submit    = 1;
    uint64_t seq     = rvk_worker_enqueue(vk, &job);

    vk->perf_submits++;
    vk->cmd_recording = 0;

    if (do_async) {
        vk->inflight          = 1;
        vk->inflight_slot     = slot;
        vk->inflight_batch_id = vk->batch_id;
        vk->inflight_job_seq  = seq;
        vk->inflight_has_rb   = 1;
        vk->inflight_rb_w     = rb_w;
        vk->inflight_rb_h     = rb_h;
        vk->inflight_rb_mc    = rb_mc;
        vk->inflight_rb_pitch = rb_pitch;
        vk->inflight_rb_fmt   = rb_fmt;
        vk->inflight_rb_gen   = s->render_gen;
        uint32_t cpp          = rvk_color_cpp(rb_fmt);
        uint32_t stride       = (rb_pitch >= rb_w ? rb_pitch : rb_w) * cpp;
        dev->r3d.async_rb_pending = 1;
        dev->r3d.async_rb_vram    = radeon_mc_to_vram(dev, rb_mc);
        dev->r3d.async_rb_size    = rb_h * stride;
        rvk_reset_ring_for_slot(vk, slot ^ 1u);
        vk->batch_id++;
    } else {
        uint64_t t_vk0 = radeon_do_log ? rvk_now_us() : 0u;
        rvk_worker_wait_seq(vk, seq);
        if (vk->last_submit_result[slot] == VK_SUCCESS)
            vk->vkWaitForFences(vk->device, 1, &vk->fences[slot], VK_TRUE, UINT64_MAX);
        if (radeon_do_log)
            vk->perf_vk_us += rvk_now_us() - t_vk0;
        vk->inflight_batch_id = 0u;
        uint64_t t_rb0 = radeon_do_log ? rvk_now_us() : 0u;
        rvk_readback_color_to_vram(dev, slot, rb_w, rb_h, rb_mc, rb_pitch, rb_fmt);
        if (radeon_do_log)
            vk->perf_rb_us += rvk_now_us() - t_rb0;
        if (vk->num_draws == 0u && vk->num_tex_uploads == 0u)
            rvk_reset_ring_for_slot(vk, slot);
        vk->batch_id++;
    }

    if (radeon_do_log)
        vk->perf_flush_nested_us += rvk_now_us() - t_start;
}

static void
rvk_sync_slot_vram(radeon_t *dev, int slot_idx)
{
    rvk_sync_slot_vram_ex(dev, slot_idx, 0);
}

static void
radeon_vk_flush_ex(radeon_t *dev, int need_vram_readback, int force_submit, int async)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready)
        return;
    if (vk->num_draws == 0u) {
        if (vk->num_tex_uploads > 0u) {
            uint64_t t_s0 = radeon_do_log ? rvk_now_us() : 0u;
            rvk_flush_tex_uploads_only(dev, force_submit || need_vram_readback,
                                       async && !need_vram_readback);
            if (radeon_do_log)
                vk->perf_flush_nested_us += rvk_now_us() - t_s0;
        } else if ((force_submit || need_vram_readback) && vk->cmd_recording) {
            uint64_t t_s0 = radeon_do_log ? rvk_now_us() : 0u;
            rvk_submit_cmdbuf_ex(dev, async && !need_vram_readback, 0, 0, 0, 0, 0, 0);
            if (radeon_do_log)
                vk->perf_flush_nested_us += rvk_now_us() - t_s0;
        }
        return;
    }

    uint64_t t_flush_start = radeon_do_log ? rvk_now_us() : 0u;
    memset(vk->last_tex_valid, 0, sizeof(vk->last_tex_valid));

    uint32_t w = vk->rt_w;
    uint32_t h = vk->rt_h;

    /* If this slot holds an unreadback render for a DIFFERENT VRAM target, sync it first. */
    if (vk->vram_dirty && vk->gpu_color_valid && vk->gpu_color_off != vk->batch_color_offset) {
        rvk_save_cur_rt(vk);
        rvk_sync_slot_vram(dev, vk->cur_rt_idx);
    }

    int is_host_rt = (vk->batch_color_offset != 0u && !radeon_mc_is_vram(dev, vk->batch_color_offset));
    int do_readback = need_vram_readback || is_host_rt;
    if (is_host_rt) {
        force_submit = 1;
        async        = 0;
    }

    int use_fc_color = dev->r3d.rt_fast_clear
        && dev->r3d.rt_fast_clear_off == vk->batch_color_offset
        && ((uint32_t) dev->r3d.rt_fast_clear_w >= w || (w == 2048u && dev->r3d.rt_fast_clear_w >= 2047))
        && ((uint32_t) dev->r3d.rt_fast_clear_h >= h || (h == 2048u && dev->r3d.rt_fast_clear_h >= 2047));
    int      use_slot_fc = 0;
    uint32_t fc_clr_val  = dev->r3d.rt_fast_clear_val;
    if (!use_fc_color && vk->cur_rt_idx >= 0 && vk->cur_rt_idx < (int) RVK_MAX_RT_SLOTS) {
        rvk_rt_slot_t *cs = &vk->rt_slots[vk->cur_rt_idx];
        if (cs->pending_fc && cs->gpu_color_off == vk->batch_color_offset) {
            use_fc_color   = 1;
            use_slot_fc    = 1;
            fc_clr_val     = cs->pending_fc_val;
            cs->pending_fc = 0;
        }
    }

    int      use_fc_depth  = 0;
    int      fc_zb_mode    = 0;
    uint32_t fc_zb_val     = 0u;
    float    fc_zb_z       = 1.0f;
    uint32_t fc_zb_stencil = 0u;
    if (vk->batch_uses_depth) {
        for (int k = 0; k < 16; k++) {
            if (vk->pending_zb[k].mode != 0
                && (vk->pending_zb[k].zb_off == vk->batch_depth_offset || vk->pending_zb[k].zb_off == 0u)) {
                use_fc_depth         = 1;
                fc_zb_mode           = vk->pending_zb[k].mode;
                fc_zb_val            = vk->pending_zb[k].val;
                fc_zb_z              = vk->pending_zb[k].z;
                fc_zb_stencil        = vk->pending_zb[k].stencil;
                vk->pending_zb[k].mode = 0;
                break;
            }
        }
        if (!use_fc_depth && dev->r3d.zb_fast_clear
            && (dev->r3d.zb_fast_clear_off == vk->batch_depth_offset || dev->r3d.zb_fast_clear_off == 0u)) {
            use_fc_depth  = 1;
            fc_zb_mode    = dev->r3d.zb_fast_clear;
            fc_zb_val     = dev->r3d.zb_fast_clear_val;
            fc_zb_z       = dev->r3d.zb_fast_clear_z;
            fc_zb_stencil = dev->r3d.zb_fast_clear_stencil;
        }
    }

    int need_color_upload = !use_fc_color
        && (!vk->gpu_color_valid
            || dev->r3d.rt_dirty_from_vram
            || vk->gpu_color_off != vk->batch_color_offset
            || vk->gpu_color_pitch != vk->batch_color_pitch
            || vk->gpu_color_fmt != vk->batch_color_fmt);

    int need_depth_upload = vk->batch_uses_depth && !use_fc_depth
        && (!vk->gpu_depth_valid
            || dev->r3d.zb_dirty_from_vram
            || vk->gpu_depth_off != vk->batch_depth_offset
            || vk->gpu_depth_pitch != vk->batch_depth_pitch
            || vk->gpu_depth_fmt != vk->batch_depth_fmt);

    /* If another live RT slot already holds the valid GPU depth/stencil contents
       for this exact shared VRAM Z-buffer (e.g. double-buffered color RTs sharing
       one Z-buffer when a game draws with Z before clearing), copy it GPU-to-GPU
       instead of uploading 12 MB of stale depth bytes from svga.vram on the CPU! */
    VkImage depth_copy_src = VK_NULL_HANDLE;
    if (need_depth_upload && !dev->r3d.zb_dirty_from_vram && vk->batch_depth_offset != 0u) {
        uint32_t dhi = vk->rt_slots_hi;
        for (uint32_t i = 0; i < dhi; i++) {
            if ((int) i == vk->cur_rt_idx)
                continue;
            const rvk_rt_slot_t *s = &vk->rt_slots[i];
            if (s->gpu_depth_valid && s->depth_layout_ready && s->depth_img != VK_NULL_HANDLE
                && s->gpu_depth_off == vk->batch_depth_offset
                && s->gpu_depth_pitch == vk->batch_depth_pitch
                && s->gpu_depth_fmt == vk->batch_depth_fmt
                && s->w == w && s->h == h) {
                depth_copy_src    = s->depth_img;
                need_depth_upload = 0;
                break;
            }
        }
    }

    int do_submit = (do_readback || force_submit);

    /* Finish any prior async submission before reusing shared RT upload/readback staging buffers
       or before swapping command/ring slots on submit. */
    if (vk->inflight && (need_color_upload || need_depth_upload || do_submit))
        rvk_finish_inflight(dev);

    /* Submit any prior recorded passes if we need the shared RT upload staging
       buffer or if descriptor pool headroom is low. */
    if (vk->cmd_recording
        && (need_color_upload || need_depth_upload
            || __atomic_load_n(&vk->desc_sets_used[vk->cur_slot], __ATOMIC_RELAXED) + vk->num_draws >= RVK_MAX_DESC_SETS)) {
        rvk_submit_cmdbuf(dev);
    }

    /* 1. Upload VRAM color / depth only when guest modified them or target changed */
    if (need_color_upload) {
        rvk_upload_color_from_vram(dev, w, h, vk->batch_color_offset,
                                   vk->batch_color_pitch, vk->batch_color_fmt);
        vk->perf_up_col++;
        if (radeon_do_log) {
            if (!vk->gpu_color_valid)
                vk->perf_up_inv++;
            else if (dev->r3d.rt_dirty_from_vram)
                vk->perf_up_drt++;
            else if (vk->gpu_color_off != vk->batch_color_offset)
                vk->perf_up_off++;
            else
                vk->perf_up_pf++;
            static uint32_t upc_trace = 0;
            if (vk->total_flushes > 200u && upc_trace < 12u) {
                upc_trace++;
                radeon_log("RADEON VK UPC[%u]: rt=%ux%u col=0x%08x gpu=0x%08x(v=%d,p=%u/%u,f=%u/%u) drt=%d fcz=%d slot=%d\n",
                           upc_trace, w, h, vk->batch_color_offset, vk->gpu_color_off,
                           vk->gpu_color_valid, vk->gpu_color_pitch, vk->batch_color_pitch,
                           vk->gpu_color_fmt, vk->batch_color_fmt,
                           dev->r3d.rt_dirty_from_vram, use_fc_depth, vk->cur_rt_idx);
            }
        }
    } else if (use_fc_color) {
        vk->perf_fc_col++;
    }
    if (need_depth_upload) {
        rvk_upload_depth_from_vram(dev, w, h, vk->batch_depth_offset,
                                   vk->batch_depth_pitch, vk->batch_depth_fmt);
        vk->perf_up_zb++;
    } else if (use_fc_depth) {
        vk->perf_fc_zb++;
    }

    /* 2. Build pass job and hand off command-buffer recording (+ optional submit) to background worker! */
    uint64_t t_rec0      = radeon_do_log ? rvk_now_us() : 0u;
    uint32_t slot        = vk->cur_slot;
    uint32_t cur_buf     = vk->cur_pass_buf;
    uint32_t num_draws   = vk->num_draws;
    uint32_t num_tex_up  = vk->num_tex_uploads;
    uint32_t save_c_off  = vk->batch_color_offset;
    uint32_t save_c_ptch = vk->batch_color_pitch;
    uint32_t save_c_fmt  = vk->batch_color_fmt;

    if (do_readback)
        rvk_release_staging_slot(dev, slot);

    rvk_job_t job         = { 0 };
    job.kind              = RVK_JOB_PASS;
    job.slot              = slot;
    job.pass_buf_idx      = (int) cur_buf;
    job.num_draws         = num_draws;
    job.num_tex_uploads   = num_tex_up;
    job.w                 = w;
    job.h                 = h;
    job.color_img         = vk->color_img;
    job.depth_img         = vk->depth_img;
    job.fb                = vk->fb;
    job.use_fc_color      = use_fc_color;
    job.need_color_upload = need_color_upload;
    job.use_fc_depth      = use_fc_depth;
    job.need_depth_upload = need_depth_upload;
    job.depth_copy_src    = depth_copy_src;
    job.clear_depth_init  = (!use_fc_depth && !need_depth_upload && depth_copy_src == VK_NULL_HANDLE && !vk->depth_layout_ready);
    job.do_readback       = do_readback;
    job.do_submit         = do_submit;

    if (use_fc_color) {
        uint32_t cv   = fc_clr_val;
        uint32_t bgra = cv;
        if (save_c_fmt == RADEON_COLOR_FORMAT_RGB565)
            bgra = rvk_lut_rgb565[cv & 0xffffu];
        else if (save_c_fmt == RADEON_COLOR_FORMAT_ARGB1555)
            bgra = rvk_lut_argb1555[cv & 0xffffu];
        else if (save_c_fmt == RADEON_COLOR_FORMAT_ARGB4444) {
            uint32_t a = ((cv >> 12) & 15u) * 17u;
            uint32_t r = ((cv >> 8) & 15u) * 17u;
            uint32_t g = ((cv >> 4) & 15u) * 17u;
            uint32_t b = (cv & 15u) * 17u;
            bgra       = (a << 24) | (r << 16) | (g << 8) | b;
        }
        job.clear_color.float32[0] = (float) ((bgra >> 16) & 0xffu) * (1.0f / 255.0f);
        job.clear_color.float32[1] = (float) ((bgra >> 8) & 0xffu) * (1.0f / 255.0f);
        job.clear_color.float32[2] = (float) (bgra & 0xffu) * (1.0f / 255.0f);
        job.clear_color.float32[3] = (float) ((bgra >> 24) & 0xffu) * (1.0f / 255.0f);
        if (!use_slot_fc)
            dev->r3d.rt_fast_clear = 0;
    }

    if (use_fc_depth) {
        if (fc_zb_mode == 2) {
            job.clear_ds.depth   = 1.0f;
            job.clear_ds.stencil = 0u;
        } else if (fc_zb_mode == 3) {
            job.clear_ds.depth   = fc_zb_z;
            job.clear_ds.stencil = fc_zb_stencil;
        } else {
            uint32_t zv = fc_zb_val;
            if (vk->batch_depth_fmt == RADEON_DEPTH_FORMAT_16BIT_INT_Z) {
                job.clear_ds.depth   = (float) (zv & 0xffffu) * (1.0f / 65535.0f);
                job.clear_ds.stencil = 0u;
            } else if (vk->batch_depth_fmt == RADEON_DEPTH_FORMAT_24BIT_INT_Z) {
                job.clear_ds.depth   = (float) (zv & 0x00ffffffu) * (1.0f / 16777215.0f);
                job.clear_ds.stencil = (zv >> 24) & 0xffu;
            } else if (vk->batch_depth_fmt == RADEON_DEPTH_FORMAT_32BIT_FLOAT_Z) {
                job.clear_ds.depth   = rvk_u32_to_f32(zv);
                job.clear_ds.stencil = 0u;
            } else {
                job.clear_ds.depth   = (float) ((double) zv * (1.0 / 4294967295.0));
                job.clear_ds.stencil = 0u;
            }
        }
        vk->depth_layout_ready = 1;
        if (dev->r3d.zb_fast_clear_off == vk->batch_depth_offset || dev->r3d.zb_fast_clear_off == 0u)
            dev->r3d.zb_fast_clear = 0;
    } else if (need_depth_upload || depth_copy_src != VK_NULL_HANDLE || job.clear_depth_init) {
        vk->depth_layout_ready = 1;
    }

    uint64_t seq                     = rvk_worker_enqueue(vk, &job);
    vk->pass_bufs[cur_buf].busy_seq  = seq;
    uint32_t next_buf                = (cur_buf + 1u) & (RVK_DRAW_BUFS - 1u);
    if (vk->pass_bufs[next_buf].busy_seq != 0u)
        rvk_worker_wait_seq(vk, vk->pass_bufs[next_buf].busy_seq);
    vk->cur_pass_buf = next_buf;
    vk->draws        = vk->pass_bufs[next_buf].draws;
    vk->tex_uploads  = vk->pass_bufs[next_buf].tex_uploads;

    if (radeon_do_log)
        vk->perf_rec_us += rvk_now_us() - t_rec0;

    /* Update GPU RT slot state (valid immediately for subsequent GPU passes in this cmd_buf!).
       Host-memory (AGP/GART) RTs are synchronously read back to guest RAM and left
       un-cached in GPU slot state so subsequent CPU writes or scratch-buffer reuse
       are never shadowed by stale Vulkan RT contents. */
    vk->vram_dirty      = do_readback ? 0 : 1;
    vk->gpu_color_valid = is_host_rt ? 0 : 1;
    vk->gpu_color_off   = save_c_off;
    vk->gpu_color_pitch = save_c_ptch;
    vk->gpu_color_fmt   = save_c_fmt;
    rvk_mark_rt_dirty_bit(vk, vk->cur_rt_idx, vk->vram_dirty);
    if (vk->batch_uses_depth) {
        vk->gpu_depth_valid = 1;
        vk->gpu_depth_off   = vk->batch_depth_offset;
        vk->gpu_depth_pitch = vk->batch_depth_pitch;
        vk->gpu_depth_fmt   = vk->batch_depth_fmt;
        if (vk->batch_writes_depth && vk->batch_depth_offset != 0u) {
            for (int i = 0; i < (int) RVK_MAX_RT_SLOTS; i++) {
                if (i != vk->cur_rt_idx && vk->rt_slots[i].gpu_depth_valid
                    && vk->rt_slots[i].gpu_depth_off == vk->batch_depth_offset)
                    vk->rt_slots[i].gpu_depth_valid = 0;
            }
        }
    }
    rvk_save_cur_rt(vk);
    uint64_t new_render_gen = ++vk->rt_render_gen_tick;
    if (vk->cur_rt_idx >= 0 && vk->cur_rt_idx < (int) RVK_MAX_RT_SLOTS) {
        vk->rt_slots[vk->cur_rt_idx].pending_fc = 0;
        vk->rt_slots[vk->cur_rt_idx].render_gen = new_render_gen;
    }
    /* Invalidate any obsolete direct_fb snapshot of this render target when we are
       writing fresh pixels synchronously to VRAM or rendering to a non-scanout
       backbuffer (preventing stale N-2 frames from leaking into 2D/texture reads). */
    uint32_t cur_scanout_mc = radeon_mc_fb_start(dev)
        + radeon_mc_to_vram(dev, dev->display_base_addr + (dev->crtc_offset_latched & 0x07fffff8u));
    for (int df = 0; df < 2; df++) {
        if (dev->r3d.direct_fb[df].valid && dev->r3d.direct_fb[df].mc == save_c_off
            && ((do_readback && !async) || save_c_off != cur_scanout_mc)) {
            if (dev->scan_busy && dev->scan_dfb_slot == df) {
                radeon_display_scanout_wait(dev);
                dev->scan_frame_active = 0;
            }
            dev->r3d.direct_fb[df].valid = 0;
            vk->dfb_render_gen[df]       = 0u;
        }
    }

    vk->total_flushes++;
    vk->perf_flushes++;
    vk->perf_draws += num_draws;
    if (radeon_do_log && vk->total_flushes <= 24u) {
        radeon_log("RADEON VK: flush #%llu draws=%u tex_up=%u rt=%ux%u col=0x%08x(p=%u,fmt=%u) z=%d fc=(%d,%d)%s\n",
                   (unsigned long long) vk->total_flushes, num_draws, num_tex_up,
                   w, h, save_c_off, save_c_ptch, save_c_fmt,
                   vk->batch_uses_depth, use_fc_color, use_fc_depth,
                   is_host_rt ? " [HOST_RT]" : "");
    }

    /* Reset per-pass draw queue (keep streaming vb/ib/ubo/cmd_buf live until submit!) */
    vk->num_draws               = 0;
    vk->num_tex_uploads         = 0;
    vk->batch_uses_depth        = 0;
    vk->batch_writes_depth      = 0;
    dev->r3d.rt_dirty_from_vram = 0;
    dev->r3d.zb_dirty_from_vram = 0;

    /* 3. Update submission / ring state */
    if (!do_submit) {
        vk->cmd_recording = 1;
    } else if (async) {
        vk->perf_submits++;
        vk->cmd_recording     = 0;
        vk->inflight          = 1;
        vk->inflight_slot     = slot;
        vk->inflight_batch_id = vk->batch_id;
        vk->inflight_job_seq  = seq;
        vk->inflight_has_rb   = do_readback;
        vk->inflight_rb_w     = w;
        vk->inflight_rb_h     = h;
        vk->inflight_rb_mc    = save_c_off;
        vk->inflight_rb_pitch = save_c_ptch;
        vk->inflight_rb_fmt   = save_c_fmt;
        vk->inflight_rb_gen   = new_render_gen;
        if (do_readback) {
            uint32_t cpp              = rvk_color_cpp(save_c_fmt);
            uint32_t stride           = (save_c_ptch >= w ? save_c_ptch : w) * cpp;
            dev->r3d.async_rb_pending = 1;
            dev->r3d.async_rb_vram    = radeon_mc_to_vram(dev, save_c_off);
            dev->r3d.async_rb_size    = h * stride;
        }
        rvk_reset_ring_for_slot(vk, slot ^ 1u);
        vk->batch_id++;
    } else {
        vk->perf_submits++;
        vk->cmd_recording = 0;
        uint64_t t_vk0    = radeon_do_log ? rvk_now_us() : 0u;
        rvk_worker_wait_seq(vk, seq);
        if (vk->last_submit_result[slot] == VK_SUCCESS)
            vk->vkWaitForFences(vk->device, 1, &vk->fences[slot], VK_TRUE, UINT64_MAX);
        if (radeon_do_log)
            vk->perf_vk_us += rvk_now_us() - t_vk0;
        vk->inflight_batch_id = 0u;
        if (do_readback) {
            uint64_t t_rb0 = radeon_do_log ? rvk_now_us() : 0u;
            rvk_readback_color_to_vram(dev, slot, w, h, save_c_off, save_c_ptch, save_c_fmt);
            if (radeon_do_log)
                vk->perf_rb_us += rvk_now_us() - t_rb0;
        }
        rvk_reset_ring_for_slot(vk, slot);
        vk->batch_id++;
    }
    if (radeon_do_log)
        vk->perf_flush_nested_us += rvk_now_us() - t_flush_start;
}

void
radeon_vk_flush(radeon_t *dev)
{
    radeon_vk_flush_ex(dev, 0, 0, 0);
}

void
radeon_vk_flush_host_rt(radeon_t *dev)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready)
        return;
    if (vk->num_draws > 0u && vk->batch_color_offset != 0u
        && !radeon_mc_is_vram(dev, vk->batch_color_offset)) {
        radeon_vk_flush_ex(dev, 1, 1, 0);
    }
}

void
radeon_vk_flush_vram(radeon_t *dev)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready)
        return;
    if (vk->inflight)
        rvk_finish_inflight(dev);
    if (dev->r3d.direct_fb[0].valid || dev->r3d.direct_fb[1].valid)
        radeon_vk_materialize_direct_fb(dev);
    if (vk->num_draws > 0u)
        radeon_vk_flush_ex(dev, 1, 1, 0);
    else if (vk->cmd_recording)
        rvk_submit_cmdbuf(dev);
    rvk_save_cur_rt(vk);
    for (int i = 0; i < (int) RVK_MAX_RT_SLOTS; i++) {
        if (vk->rt_slots[i].vram_dirty)
            rvk_sync_slot_vram(dev, i);
    }
}

void
radeon_vk_flush_target_vram(radeon_t *dev, uint32_t target_mc)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready)
        return;
    if (vk->inflight && vk->inflight_has_rb && vk->inflight_rb_mc == target_mc)
        rvk_finish_inflight(dev);
    if (vk->num_draws > 0u && vk->batch_color_offset == target_mc) {
        radeon_vk_flush_ex(dev, 1, 1, 0);
        return;
    }
    rvk_save_cur_rt(vk);
    int synced_rt = 0;
    for (uint32_t i = 0; i < vk->rt_slots_hi; i++) {
        rvk_rt_slot_t *s = &vk->rt_slots[i];
        if (s->gpu_color_valid && s->vram_dirty && s->gpu_color_off == target_mc) {
            int mat = 0;
            for (int df = 0; df < 2; df++) {
                if (dev->r3d.direct_fb[df].valid && dev->r3d.direct_fb[df].mc == target_mc
                    && vk->dfb_render_gen[df] == s->render_gen) {
                    radeon_vk_materialize_direct_fb_slot(dev, df);
                    mat = 1;
                    break;
                }
            }
            if (!mat) {
                for (int df = 0; df < 2; df++) {
                    if (dev->r3d.direct_fb[df].valid && dev->r3d.direct_fb[df].mc == target_mc) {
                        if (dev->scan_busy && dev->scan_dfb_slot == df) {
                            radeon_display_scanout_wait(dev);
                            dev->scan_frame_active = 0;
                        }
                        dev->r3d.direct_fb[df].valid = 0;
                        vk->dfb_render_gen[df]       = 0u;
                    }
                }
                rvk_sync_slot_vram(dev, (int) i);
            }
            synced_rt = 1;
        }
    }
    if (!synced_rt) {
        for (int s = 0; s < 2; s++) {
            if (dev->r3d.direct_fb[s].valid && dev->r3d.direct_fb[s].mc == target_mc) {
                radeon_vk_materialize_direct_fb_slot(dev, s);
                return;
            }
        }
    }
}

void
radeon_vk_flush_target_vram_async(radeon_t *dev, uint32_t target_mc)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready)
        return;
    if (vk->num_draws > 0u && vk->batch_color_offset == target_mc) {
        radeon_vk_flush_ex(dev, 1, 1, 1);
        return;
    }
    rvk_save_cur_rt(vk);
    for (uint32_t i = 0; i < vk->rt_slots_hi; i++) {
        rvk_rt_slot_t *s = &vk->rt_slots[i];
        if (s->gpu_color_valid && s->vram_dirty && s->gpu_color_off == target_mc) {
            for (int df = 0; df < 2; df++) {
                if (dev->r3d.direct_fb[df].valid && dev->r3d.direct_fb[df].mc == target_mc
                    && vk->dfb_render_gen[df] == s->render_gen)
                    return;
            }
            for (int df = 0; df < 2; df++) {
                if (dev->r3d.direct_fb[df].valid && dev->r3d.direct_fb[df].mc == target_mc) {
                    if (dev->scan_busy && dev->scan_dfb_slot == df) {
                        radeon_display_scanout_wait(dev);
                        dev->scan_frame_active = 0;
                    }
                    dev->r3d.direct_fb[df].valid = 0;
                    vk->dfb_render_gen[df]       = 0u;
                }
            }
            rvk_sync_slot_vram_ex(dev, (int) i, 1);
            return;
        }
    }
}

void
radeon_vk_sync_vram_range(radeon_t *dev, uint32_t mc_start, uint32_t mc_end)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready || mc_end <= mc_start)
        return;

    if (vk->inflight && vk->inflight_has_rb) {
        uint32_t ccpp   = rvk_color_cpp(vk->inflight_rb_fmt);
        uint32_t col_sz = (vk->inflight_rb_pitch >= vk->inflight_rb_w ? vk->inflight_rb_pitch : vk->inflight_rb_w) * ccpp * vk->inflight_rb_h;
        if (mc_start < vk->inflight_rb_mc + col_sz && mc_end > vk->inflight_rb_mc)
            rvk_finish_inflight(dev);
    }
    if (vk->num_draws > 0u && vk->batch_color_offset != 0u) {
        uint32_t ccpp   = rvk_color_cpp(vk->batch_color_fmt);
        uint32_t col_sz = (vk->batch_color_pitch >= vk->rt_w ? vk->batch_color_pitch : vk->rt_w) * ccpp * vk->rt_h;
        if (mc_start < vk->batch_color_offset + col_sz && mc_end > vk->batch_color_offset)
            radeon_vk_flush_ex(dev, 1, 1, 0);
    }
    rvk_save_cur_rt(vk);
    for (uint32_t widx = 0u; widx < 2u; widx++) {
        uint64_t dm = vk->rt_dirty_mask[widx];
        while (dm) {
            uint32_t       bit = (uint32_t) __builtin_ctzll(dm);
            dm &= dm - 1ull;
            uint32_t       i = (widx << 6) | bit;
            rvk_rt_slot_t *s = &vk->rt_slots[i];
            if (!s->gpu_color_valid || !s->gpu_color_off || !s->vram_dirty) {
                vk->rt_dirty_mask[widx] &= ~(1ull << bit);
                continue;
            }
            uint32_t ccpp   = rvk_color_cpp(s->gpu_color_fmt);
            uint32_t col_sz = (s->gpu_color_pitch >= s->w ? s->gpu_color_pitch : s->w) * ccpp * s->h;
            if (mc_start < s->gpu_color_off + col_sz && mc_end > s->gpu_color_off) {
                int mat = 0;
                for (int df = 0; df < 2; df++) {
                    if (dev->r3d.direct_fb[df].valid && dev->r3d.direct_fb[df].mc == s->gpu_color_off
                        && vk->dfb_render_gen[df] == s->render_gen) {
                        radeon_vk_materialize_direct_fb_slot(dev, df);
                        mat = 1;
                        break;
                    }
                }
                if (!mat) {
                    for (int df = 0; df < 2; df++) {
                        if (dev->r3d.direct_fb[df].valid && dev->r3d.direct_fb[df].mc == s->gpu_color_off) {
                            if (dev->scan_busy && dev->scan_dfb_slot == df) {
                                radeon_display_scanout_wait(dev);
                                dev->scan_frame_active = 0;
                            }
                            dev->r3d.direct_fb[df].valid = 0;
                            vk->dfb_render_gen[df]       = 0u;
                        }
                    }
                    rvk_sync_slot_vram(dev, (int) i);
                }
            }
        }
    }
    for (int df = 0; df < 2; df++) {
        if (dev->r3d.direct_fb[df].valid
            && mc_start < dev->r3d.direct_fb[df].mc + dev->r3d.direct_fb[df].size
            && mc_end > dev->r3d.direct_fb[df].mc)
            radeon_vk_materialize_direct_fb_slot(dev, df);
    }
}

void
radeon_vk_sync_and_invalidate_vram_range(radeon_t *dev, uint32_t mc_start, uint32_t mc_end)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready || mc_end <= mc_start)
        return;

    radeon_vk_sync_vram_range(dev, mc_start, mc_end);
    radeon_vk_invalidate_mc(dev, mc_start, mc_end);
}

void
radeon_vk_finish_async(radeon_t *dev)
{
    rvk_finish_inflight(dev);
}

void
radeon_vk_invalidate_mc(radeon_t *dev, uint32_t mc_start, uint32_t mc_end)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready || mc_end <= mc_start)
        return;

    if (vk->inflight && vk->inflight_has_rb) {
        uint32_t ccpp   = rvk_color_cpp(vk->inflight_rb_fmt);
        uint32_t col_sz = (vk->inflight_rb_pitch >= vk->inflight_rb_w ? vk->inflight_rb_pitch : vk->inflight_rb_w) * ccpp * vk->inflight_rb_h;
        if (mc_start < vk->inflight_rb_mc + col_sz && mc_end > vk->inflight_rb_mc)
            rvk_finish_inflight(dev);
    }
    /* Note: do NOT clear direct_fb[s].valid here; GPU fast-clears do not overwrite
       rt_color_staging[s], so keeping direct_fb[s] intact prevents mid-frame fallback
       to stale svga->vram pixels! Direct CPU/2D writes materialize via LFB/2D sync. */

    rvk_save_cur_rt(vk);
    uint32_t rt_hi = vk->rt_slots_hi <= RVK_MAX_RT_SLOTS ? vk->rt_slots_hi : RVK_MAX_RT_SLOTS;
    for (uint32_t i = 0; i < rt_hi; i++) {
        rvk_rt_slot_t *s = &vk->rt_slots[i];
        if (s->fb == VK_NULL_HANDLE)
            continue;
        if (s->gpu_color_valid && s->gpu_color_off) {
            uint32_t ccpp   = rvk_color_cpp(s->gpu_color_fmt);
            uint32_t col_sz = (s->gpu_color_pitch >= s->w ? s->gpu_color_pitch : s->w) * ccpp * s->h;
            if (mc_start < s->gpu_color_off + col_sz && mc_end > s->gpu_color_off) {
                s->gpu_color_valid = 0;
                s->vram_dirty      = 0;
                s->pending_fc      = 0;
                rvk_mark_rt_dirty_bit(vk, (int) i, 0);
                rvk_mark_rt_live_bit(vk, (int) i, 0);
            }
        }
        if (s->gpu_depth_valid && s->gpu_depth_off) {
            uint32_t dcpp  = rvk_depth_cpp(s->gpu_depth_fmt);
            uint32_t zb_sz = (s->gpu_depth_pitch >= s->w ? s->gpu_depth_pitch : s->w) * dcpp * s->h;
            if (mc_start < s->gpu_depth_off + zb_sz && mc_end > s->gpu_depth_off)
                s->gpu_depth_valid = 0;
        }
    }
    for (int k = 0; k < 16; k++) {
        if (vk->pending_zb[k].mode != 0 && vk->pending_zb[k].zb_off >= mc_start && vk->pending_zb[k].zb_off < mc_end)
            vk->pending_zb[k].mode = 0;
    }
    if (vk->cur_rt_idx >= 0 && vk->cur_rt_idx < (int) RVK_MAX_RT_SLOTS) {
        vk->gpu_color_valid = vk->rt_slots[vk->cur_rt_idx].gpu_color_valid;
        vk->vram_dirty      = vk->rt_slots[vk->cur_rt_idx].vram_dirty;
        vk->gpu_depth_valid = vk->rt_slots[vk->cur_rt_idx].gpu_depth_valid;
    }
}

int
radeon_vk_try_slot_fast_clear(radeon_t *dev, uint32_t dst_mc, uint32_t dst_pitch,
                              int bpp, int w, int h, uint32_t clr)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready || dst_mc == 0u || w <= 0 || h <= 0 || bpp <= 0)
        return 0;

    rvk_save_cur_rt(vk);
    uint32_t rt_hi = vk->rt_slots_hi <= RVK_MAX_RT_SLOTS ? vk->rt_slots_hi : RVK_MAX_RT_SLOTS;
    for (uint32_t i = 0; i < rt_hi; i++) {
        rvk_rt_slot_t *s = &vk->rt_slots[i];
        if (s->fb == VK_NULL_HANDLE || s->gpu_color_off != dst_mc)
            continue;
        if (((uint32_t) w < s->w && !(s->w == 2048u && w >= 2047))
            || ((uint32_t) h < s->h && !(s->h == 2048u && h >= 2047)))
            continue;
        if (rvk_color_cpp(s->gpu_color_fmt) != (uint32_t) bpp)
            continue;

        if ((int) i == vk->cur_rt_idx && vk->num_draws > 0u)
            radeon_vk_flush(dev);

        s->pending_fc       = 1;
        s->pending_fc_val   = clr;
        s->pending_fc_pitch = dst_pitch;
        s->pending_fc_bpp   = bpp;
        s->gpu_color_valid  = 1;
        s->vram_dirty       = 1;
        s->render_gen       = ++vk->rt_render_gen_tick;
        rvk_mark_rt_dirty_bit(vk, (int) i, 1);
        rvk_mark_rt_live_bit(vk, (int) i, s->color_view != VK_NULL_HANDLE);
        if ((int) i == vk->cur_rt_idx) {
            vk->gpu_color_valid = 1;
            vk->vram_dirty      = 1;
        }
        return 1;
    }
    return 0;
}

int
radeon_vk_try_gpu_blit(radeon_t *dev, uint32_t src_mc, uint32_t src_pitch,
                       int sx, int sy, uint32_t dst_mc, uint32_t dst_pitch,
                       int dx, int dy, int w, int h, int bpp)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready || bpp != 4 || dx < 0 || dy < 0 || sx < 0 || sy < 0
        || w < 16 || h < 16 || (uint32_t) (dx + w) > RVK_MAX_RT_W || (uint32_t) (dy + h) > RVK_MAX_RT_H
        || (src_pitch & 3u) != 0u || (dst_pitch & 3u) != 0u
        || src_mc == 0u || dst_mc == 0u || src_mc == dst_mc)
        return 0;

    uint32_t src_pp = src_pitch >> 2;
    uint32_t dst_pp = dst_pitch >> 2;

    /* Never intercept a 2D blit targeting the currently scanned-out CRTC surface. */
    uint32_t scanout_mc = radeon_mc_fb_start(dev)
        + radeon_mc_to_vram(dev, dev->display_base_addr + (dev->crtc_offset_latched & 0x07fffff8u));
    if (dst_mc == scanout_mc)
        return 0;

    /* If src_mc has a pending fast-clear without draws, let the normal path handle it. */
    if (dev->r3d.rt_fast_clear && dev->r3d.rt_fast_clear_off == src_mc && vk->num_draws == 0u)
        return 0;

    /* If src_mc is the currently active uncommitted 3D batch, record its pass into
       the current command buffer (no submit, no readback) so s_src is up to date. */
    if (vk->num_draws > 0u && vk->batch_color_offset == src_mc
        && vk->batch_color_fmt == RADEON_COLOR_FORMAT_ARGB8888
        && vk->batch_color_pitch == src_pp
        && (uint32_t) (sx + w) <= vk->rt_w && (uint32_t) (sy + h) <= vk->rt_h) {
        radeon_vk_flush_ex(dev, 0, 0, 0);
    }

    rvk_save_cur_rt(vk);
    int src_idx = -1;
    for (uint32_t i = 0; i < vk->rt_slots_hi; i++) {
        rvk_rt_slot_t *s = &vk->rt_slots[i];
        if (s->fb != VK_NULL_HANDLE && s->gpu_color_valid && !s->pending_fc
            && s->gpu_color_off == src_mc && s->gpu_color_pitch == src_pp
            && s->gpu_color_fmt == RADEON_COLOR_FORMAT_ARGB8888
            && (uint32_t) (sx + w) <= s->w && (uint32_t) (sy + h) <= s->h) {
            src_idx = (int) i;
            break;
        }
    }
    if (src_idx < 0)
        return 0;

    /* Flush any other pending draws in the current command buffer (no submit/readback)
       so prior draws that sampled the previous contents of dst_mc finish before overwrite. */
    if (vk->num_draws > 0u)
        radeon_vk_flush_ex(dev, 0, 0, 0);

    /* Ensure the source image is not evicted while acquiring a destination RT slot. */
    vk->rt_slots[src_idx].last_used = ++vk->rt_lru_tick;

    int     dst_idx      = -1;
    uint8_t preserve_dst = 0u;
    int     saved_rt     = vk->cur_rt_idx;

    if (dx > 0 || dy > 0) {
        /* Sub-rect update into an already-valid GPU RT slot (preserving outside pixels). */
        for (uint32_t i = 0; i < vk->rt_slots_hi; i++) {
            rvk_rt_slot_t *s = &vk->rt_slots[i];
            if ((int) i != src_idx && s->fb != VK_NULL_HANDLE && s->gpu_color_valid && !s->pending_fc
                && s->gpu_color_off == dst_mc && s->gpu_color_pitch == dst_pp
                && s->gpu_color_fmt == RADEON_COLOR_FORMAT_ARGB8888
                && (uint32_t) (dx + w) <= s->w && (uint32_t) (dy + h) <= s->h) {
                dst_idx      = (int) i;
                preserve_dst = 1u;
                break;
            }
        }
        if (dst_idx < 0)
            return 0;
    } else {
        /* Full-origin blit: acquire an EXACT w x h RT slot so texture sampling
           matches s->w == w && s->h == h cleanly (never reuse a taller 2048x1536
           slot for a 2048x1024 texture, which would fall back to CPU readback). */
        for (uint32_t i = 0; i < vk->rt_slots_hi; i++) {
            rvk_rt_slot_t *s = &vk->rt_slots[i];
            if ((int) i != src_idx && s->fb != VK_NULL_HANDLE
                && s->gpu_color_off == dst_mc && s->gpu_color_pitch == dst_pp
                && s->w == (uint32_t) w && s->h == (uint32_t) h) {
                dst_idx = (int) i;
                break;
            }
        }

        if (dst_idx < 0) {
            /* Invalidate any mismatched-dimension slot at dst_mc first so rvk_ensure_rt()
               Fast Path 1 never returns a larger slot with wrong height/width. */
            for (uint32_t i = 0; i < vk->rt_slots_hi; i++) {
                rvk_rt_slot_t *s = &vk->rt_slots[i];
                if ((int) i != src_idx && s->fb != VK_NULL_HANDLE && s->gpu_color_valid
                    && s->gpu_color_off == dst_mc
                    && (s->w != (uint32_t) w || s->h != (uint32_t) h)) {
                    s->gpu_color_valid = 0;
                    s->vram_dirty      = 0;
                    s->pending_fc      = 0;
                    rvk_mark_rt_dirty_bit(vk, (int) i, 0);
                    rvk_mark_rt_live_bit(vk, (int) i, 0);
                    if ((int) i == vk->cur_rt_idx) {
                        vk->gpu_color_valid = 0;
                        vk->vram_dirty      = 0;
                    }
                    if ((int) i == saved_rt)
                        saved_rt = -1;
                }
            }
            if (!rvk_ensure_rt(dev, vk, (uint32_t) w, (uint32_t) h, dst_mc, dst_pp))
                return 0;
            dst_idx = vk->cur_rt_idx;
            if (dst_idx < 0 || dst_idx == src_idx
                || vk->rt_slots[dst_idx].w != (uint32_t) w
                || vk->rt_slots[dst_idx].h != (uint32_t) h) {
                if (saved_rt >= 0 && saved_rt != vk->cur_rt_idx)
                    rvk_load_cur_rt(vk, saved_rt);
                return 0;
            }
        }
    }

    /* Invalidate any other RT slots or direct_fb entries overlapping dst_mc. */
    uint32_t dst_end = dst_mc + dst_pitch * (uint32_t) (dy + h);
    for (uint32_t i = 0; i < vk->rt_slots_hi; i++) {
        if ((int) i == dst_idx || (int) i == src_idx)
            continue;
        rvk_rt_slot_t *s = &vk->rt_slots[i];
        if (!s->gpu_color_valid || !s->gpu_color_off)
            continue;
        uint32_t ccpp   = rvk_color_cpp(s->gpu_color_fmt);
        uint32_t col_sz = (s->gpu_color_pitch >= s->w ? s->gpu_color_pitch : s->w) * ccpp * s->h;
        if (dst_mc < s->gpu_color_off + col_sz && dst_end > s->gpu_color_off) {
            s->gpu_color_valid = 0;
            s->vram_dirty      = 0;
            s->pending_fc      = 0;
            rvk_mark_rt_dirty_bit(vk, (int) i, 0);
            rvk_mark_rt_live_bit(vk, (int) i, 0);
            if ((int) i == saved_rt)
                saved_rt = -1;
        }
    }
    for (int df = 0; df < 2; df++) {
        if (dev->r3d.direct_fb[df].valid
            && dst_mc < dev->r3d.direct_fb[df].mc + dev->r3d.direct_fb[df].size
            && dst_end > dev->r3d.direct_fb[df].mc) {
            if (dev->scan_busy && dev->scan_dfb_slot == df) {
                radeon_display_scanout_wait(dev);
                dev->scan_frame_active = 0;
            }
            dev->r3d.direct_fb[df].valid = 0;
            vk->dfb_render_gen[df]       = 0u;
        }
    }

    if (dst_idx < 0 || dst_idx >= (int) RVK_MAX_RT_SLOTS)
        return 0;

    rvk_rt_slot_t *s_src    = &vk->rt_slots[src_idx];
    rvk_rt_slot_t *s_dst    = &vk->rt_slots[dst_idx];
    uint32_t       old_off  = s_dst->gpu_color_off;
    int            was_live = s_dst->gpu_color_valid && s_dst->gpu_color_off && s_dst->color_view != VK_NULL_HANDLE;
    s_dst->gpu_color_valid  = 1;
    s_dst->vram_dirty       = 1;
    s_dst->pending_fc       = 0;
    s_dst->gpu_color_off    = dst_mc;
    s_dst->gpu_color_pitch  = dst_pp;
    s_dst->gpu_color_fmt    = RADEON_COLOR_FORMAT_ARGB8888;
    if (!preserve_dst)
        s_dst->gpu_depth_valid = 0;
    s_dst->last_used  = ++vk->rt_lru_tick;
    s_dst->render_gen = ++vk->rt_render_gen_tick;
    rvk_mark_rt_dirty_bit(vk, dst_idx, 1);
    rvk_mark_rt_live_bit(vk, dst_idx, s_dst->color_view != VK_NULL_HANDLE);
    if (was_live && old_off != dst_mc) {
        rvk_rebuild_rt_bloom(vk);
        rvk_rebuild_rt_dirty_2mb_mask(vk);
    }

    if (saved_rt >= 0 && saved_rt != dst_idx)
        rvk_load_cur_rt(vk, saved_rt);
    else if (vk->cur_rt_idx == dst_idx)
        rvk_load_cur_rt(vk, dst_idx);

    if (dev->r3d.rt_fast_clear && dev->r3d.rt_fast_clear_off == dst_mc)
        dev->r3d.rt_fast_clear = 0;
    if ((dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK) == dst_mc)
        dev->r3d.rt_dirty_from_vram = 0;

    memset(vk->last_tex_valid, 0, sizeof(vk->last_tex_valid));
    dev->r3d.tex_gen++;

    if (vk->num_tex_uploads >= RVK_MAX_TEX_UPLOADS)
        radeon_vk_flush_ex(dev, 0, 0, 0);

    rvk_tex_upload_t *up = &vk->tex_uploads[vk->num_tex_uploads++];
    up->image            = s_dst->color_img;
    up->src_img          = s_src->color_img;
    up->w                = (uint32_t) w;
    up->h                = (uint32_t) h;
    up->src_x            = sx;
    up->src_y            = sy;
    up->dst_x            = dx;
    up->dst_y            = dy;
    up->mip_level        = 0u;
    up->array_layer      = 0u;
    up->staging_offset   = 0u;
    up->preserve_dst     = preserve_dst;
    return 1;
}

int
radeon_vk_has_pending_draws(const radeon_t *dev)
{
    const radeon_vk_t *vk = dev->r3d.vk;
    return (vk && vk->ready && vk->num_draws > 0u) ? 1 : 0;
}

int
radeon_vk_prepare_depth_fast_clear(radeon_t *dev)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready)
        return 0;
    if (vk->num_draws == 0u)
        return 1;
    uint32_t cur_col = dev->r3d.rb3d_coloroffset & RADEON_COLOROFFSET_MASK;
    if (vk->batch_color_offset != cur_col) {
        /* Pending draws belong to a different RT (e.g. an offscreen 256x256 RT
           before returning to the main backbuffer). Flush them first so this RT
           starts cleanly with a native Vulkan depth/stencil fast-clear. */
        radeon_vk_flush(dev);
        return (vk->num_draws == 0u) ? 1 : 0;
    }
    /* Same RT: safe to fast-clear depth/stencil before the render pass if none
       of the earlier draws in this pass read or wrote the depth/stencil buffer
       (e.g. 2D menu/skybox backdrop quads drawn with Z_ENABLE=0). */
    return !vk->batch_uses_depth;
}

void
radeon_vk_arm_depth_fast_clear(radeon_t *dev, uint32_t zb_off, int mode,
                               uint32_t val, float z, uint32_t stencil)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready || mode == 0)
        return;

    rvk_save_cur_rt(vk);
    uint32_t rt_hi = vk->rt_slots_hi <= RVK_MAX_RT_SLOTS ? vk->rt_slots_hi : RVK_MAX_RT_SLOTS;
    for (uint32_t i = 0; i < rt_hi; i++) {
        if (vk->rt_slots[i].gpu_depth_valid && vk->rt_slots[i].gpu_depth_off == zb_off)
            vk->rt_slots[i].gpu_depth_valid = 0;
    }
    if (vk->gpu_depth_valid && vk->gpu_depth_off == zb_off)
        vk->gpu_depth_valid = 0;

    int free_idx = -1;
    for (int k = 0; k < 16; k++) {
        if (vk->pending_zb[k].mode != 0 && vk->pending_zb[k].zb_off == zb_off) {
            vk->pending_zb[k].mode    = mode;
            vk->pending_zb[k].val     = val;
            vk->pending_zb[k].z       = z;
            vk->pending_zb[k].stencil = stencil;
            return;
        }
        if (vk->pending_zb[k].mode == 0 && free_idx < 0)
            free_idx = k;
    }
    if (free_idx < 0) {
        memmove(&vk->pending_zb[0], &vk->pending_zb[1], 15u * sizeof(vk->pending_zb[0]));
        free_idx = 15;
    }
    vk->pending_zb[free_idx].zb_off  = zb_off;
    vk->pending_zb[free_idx].mode    = mode;
    vk->pending_zb[free_idx].val     = val;
    vk->pending_zb[free_idx].z       = z;
    vk->pending_zb[free_idx].stencil = stencil;
}

void
radeon_vk_copy_wc(void *dst, const void *src, size_t bytes)
{
    rvk_copy_wc(dst, src, bytes);
}

void
radeon_vk_perf_pflip(radeon_t *dev)
{
    radeon_vk_t *vk = dev->r3d.vk;
    if (!vk || !vk->ready || (!radeon_do_log && !perf_capture_is_active()))
        return;

    uint64_t now = rvk_now_us();
    if (vk->perf_last_pflip_us != 0u && now >= vk->perf_last_pflip_us) {
        uint64_t dt_us = now - vk->perf_last_pflip_us;
        if (dt_us < 2000000u) {
            if (vk->perf_pflip_dt_cnt < 128u)
                vk->perf_pflip_dt_us[vk->perf_pflip_dt_cnt++] = (uint32_t) dt_us;
            uint32_t vgap = (dev->crtc_crnt_frame - vk->perf_last_pflip_frame) & 0x000fffffu;
            if (vgap > vk->perf_pflip_max_vgap)
                vk->perf_pflip_max_vgap = vgap;
            if (vgap >= 2u || dt_us >= 25000u)
                vk->perf_pflip_hitches++;
        }
    }
    vk->perf_last_pflip_us    = now;
    vk->perf_last_pflip_frame = dev->crtc_crnt_frame;
}

void
radeon_vk_perf_vsync(radeon_t *dev)
{
    radeon_vk_t *vk  = dev->r3d.vk;
    const int    cap = perf_capture_is_active();
    if (!vk || !vk->ready || (!radeon_do_log && !cap))
        return;

    vk->perf_vsyncs++;
    if (vk->perf_vsyncs < 60u)
        return;

    uint64_t wvk_us  = __atomic_exchange_n(&vk->perf_wvk_us, 0u, __ATOMIC_RELAXED);
    uint64_t wrec_us = __atomic_exchange_n(&vk->perf_wrec_us, 0u, __ATOMIC_RELAXED);
    if (vk->perf_flushes > 0u || dev->r3d.perf_hostdata_bytes > 0u || dev->perf_pflips > 0u) {
        double   dt_avg_ms = 0.0;
        double   dt_p95_ms = 0.0;
        double   dt_max_ms = 0.0;
        uint32_t cnt       = vk->perf_pflip_dt_cnt;
        if (cnt > 0u) {
            uint64_t sum = 0u;
            for (uint32_t i = 0u; i < cnt; i++) {
                uint32_t v = vk->perf_pflip_dt_us[i];
                sum += v;
                uint32_t j = i;
                while (j > 0u && vk->perf_pflip_dt_us[j - 1u] > v) {
                    vk->perf_pflip_dt_us[j] = vk->perf_pflip_dt_us[j - 1u];
                    j--;
                }
                vk->perf_pflip_dt_us[j] = v;
            }
            uint32_t p95_idx = ((cnt - 1u) * 95u) / 100u;
            dt_avg_ms        = (double) sum / ((double) cnt * 1000.0);
            dt_p95_ms        = (double) vk->perf_pflip_dt_us[p95_idx] / 1000.0;
            dt_max_ms        = (double) vk->perf_pflip_dt_us[cnt - 1u] / 1000.0;
        }
        char pline[288];
        snprintf(pline, sizeof(pline),
                 "RADEON PERF(60v): pf=%u fl=%u(sub=%u) dr=%u(vbh=%u,vs=%u) tup=%u upc=%u(i=%u,d=%u,o=%u,p=%u) fcc=%u upz=%u fcz=%u lut=%d vk=%.1fms(w=%.1f) rb=%.1fms rec=%.1fms(w=%.1f) draw=%.1fms upk=%.1fms cp=%.1fms mmr=%u(0x%04x) hd=%uKB dt=%.1f/%.1f/%.1fms(vg=%u,h=%u)\n",
                 dev->perf_pflips, vk->perf_flushes, vk->perf_submits, vk->perf_draws,
                 vk->perf_vb_hits, vk->perf_vram_syncs, vk->perf_tex_up,
                 vk->perf_up_col, vk->perf_up_inv, vk->perf_up_drt, vk->perf_up_off, vk->perf_up_pf,
                 vk->perf_fc_col, vk->perf_up_zb, vk->perf_fc_zb, dev->svga.lut_map,
                 (double) vk->perf_vk_us / 1000.0,
                 (double) wvk_us / 1000.0,
                 (double) vk->perf_rb_us / 1000.0,
                 (double) vk->perf_rec_us / 1000.0,
                 (double) wrec_us / 1000.0,
                 (double) vk->perf_draw_us / 1000.0,
                 (double) dev->r3d.perf_unpack_us / 1000.0,
                 (double) dev->r3d.perf_cp_us / 1000.0,
                 dev->r3d.perf_mmio_reads, dev->r3d.perf_top_rd_reg,
                 dev->r3d.perf_hostdata_bytes >> 10,
                 dt_avg_ms, dt_p95_ms, dt_max_ms,
                 vk->perf_pflip_max_vgap, vk->perf_pflip_hitches);
        if (radeon_do_log)
            radeon_log("%s", pline);
        if (cap)
            perf_capture_record_radeon_line(pline);
    }
    dev->perf_pflips             = 0;
    vk->perf_pflip_dt_cnt        = 0;
    vk->perf_pflip_max_vgap      = 0;
    vk->perf_pflip_hitches       = 0;
    vk->perf_vsyncs              = 0;
    vk->perf_flushes             = 0;
    vk->perf_submits             = 0;
    vk->perf_draws               = 0;
    vk->perf_vb_hits             = 0;
    vk->perf_vram_syncs          = 0;
    vk->perf_tex_up              = 0;
    vk->perf_up_col              = 0;
    vk->perf_up_inv              = 0;
    vk->perf_up_drt              = 0;
    vk->perf_up_off              = 0;
    vk->perf_up_pf               = 0;
    vk->perf_fc_col              = 0;
    vk->perf_up_zb               = 0;
    vk->perf_fc_zb               = 0;
    vk->perf_vk_us               = 0;
    vk->perf_rb_us               = 0;
    vk->perf_rec_us              = 0;
    vk->perf_draw_us             = 0;
    vk->perf_tex_us              = 0;
    dev->r3d.perf_hostdata_bytes = 0;
    dev->r3d.perf_mmio_reads     = 0;
    dev->r3d.perf_unpack_us      = 0;
    dev->r3d.perf_cp_us          = 0;
}

/* ------------------------------------------------------------------ */
/* Lifecycle: Init / Reset / Close.                                    */
/* ------------------------------------------------------------------ */
static int
rvk_create_dummy_texture(radeon_vk_t *vk)
{
    VkImageCreateInfo ici = { 0 };
    ici.sType             = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType         = VK_IMAGE_TYPE_2D;
    ici.format            = VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent.width      = 1;
    ici.extent.height     = 1;
    ici.extent.depth      = 1;
    ici.mipLevels         = 1;
    ici.arrayLayers       = 1;
    ici.samples           = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling            = VK_IMAGE_TILING_OPTIMAL;
    ici.usage             = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.sharingMode       = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout     = VK_IMAGE_LAYOUT_UNDEFINED;

    if (vk->vkCreateImage(vk->device, &ici, NULL, &vk->dummy_img) != VK_SUCCESS)
        return 0;

    VkMemoryRequirements mr;
    vk->vkGetImageMemoryRequirements(vk->device, vk->dummy_img, &mr);
    uint32_t mt = rvk_find_mem_type(vk, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX)
        mt = rvk_find_mem_type(vk, mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo mai = { 0 };
    mai.sType                = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize       = mr.size;
    mai.memoryTypeIndex      = mt;
    if (vk->vkAllocateMemory(vk->device, &mai, NULL, &vk->dummy_mem) != VK_SUCCESS)
        return 0;
    vk->vkBindImageMemory(vk->device, vk->dummy_img, vk->dummy_mem, 0);

    VkImageViewCreateInfo ivci           = { 0 };
    ivci.sType                           = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image                           = vk->dummy_img;
    ivci.viewType                        = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format                          = VK_FORMAT_B8G8R8A8_UNORM;
    ivci.subresourceRange.aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.levelCount     = 1;
    ivci.subresourceRange.layerCount     = 1;
    if (vk->vkCreateImageView(vk->device, &ivci, NULL, &vk->dummy_view) != VK_SUCCESS)
        return 0;

    VkSamplerCreateInfo sci = { 0 };
    sci.sType               = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter           = VK_FILTER_NEAREST;
    sci.minFilter           = VK_FILTER_NEAREST;
    sci.mipmapMode          = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU        = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci.addressModeV        = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci.addressModeW        = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    if (vk->vkCreateSampler(vk->device, &sci, NULL, &vk->dummy_sampler) != VK_SUCCESS)
        return 0;

    /* Upload single white pixel 0xffffffff (and 6 faces for dummy cube) */
    uint32_t *stg = (uint32_t *) vk->tex_staging.mapped;
    for (int f = 0; f < 6; f++)
        stg[f] = 0xffffffffu;

    /* 1x1 White Dummy Cube Texture */
    ici.flags       = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ici.arrayLayers = 6;
    if (vk->vkCreateImage(vk->device, &ici, NULL, &vk->dummy_cube_img) != VK_SUCCESS)
        return 0;
    vk->vkGetImageMemoryRequirements(vk->device, vk->dummy_cube_img, &mr);
    mt = rvk_find_mem_type(vk, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX)
        mt = rvk_find_mem_type(vk, mr.memoryTypeBits, 0);
    mai.allocationSize  = mr.size;
    mai.memoryTypeIndex = mt;
    if (vk->vkAllocateMemory(vk->device, &mai, NULL, &vk->dummy_cube_mem) != VK_SUCCESS)
        return 0;
    vk->vkBindImageMemory(vk->device, vk->dummy_cube_img, vk->dummy_cube_mem, 0);
    ivci.image                       = vk->dummy_cube_img;
    ivci.viewType                    = VK_IMAGE_VIEW_TYPE_CUBE;
    ivci.subresourceRange.layerCount = 6;
    if (vk->vkCreateImageView(vk->device, &ivci, NULL, &vk->dummy_cube_view) != VK_SUCCESS)
        return 0;

    vk->vkResetCommandPool(vk->device, vk->cmd_pool, 0);
    VkCommandBufferBeginInfo cbi = { 0 };
    cbi.sType                    = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbi.flags                    = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk->vkBeginCommandBuffer(vk->cmd_buf, &cbi);

    rvk_img_barrier(vk, vk->cmd_buf, vk->dummy_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    0, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

    VkBufferImageCopy reg           = { 0 };
    reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.layerCount = 1;
    reg.imageExtent.width           = 1;
    reg.imageExtent.height          = 1;
    reg.imageExtent.depth           = 1;
    vk->vkCmdCopyBufferToImage(vk->cmd_buf, vk->tex_staging.buf, vk->dummy_img,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);

    rvk_img_barrier(vk, vk->cmd_buf, vk->dummy_img, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

    VkImageMemoryBarrier cbar           = { 0 };
    cbar.sType                          = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    cbar.oldLayout                      = VK_IMAGE_LAYOUT_UNDEFINED;
    cbar.newLayout                      = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    cbar.srcQueueFamilyIndex            = VK_QUEUE_FAMILY_IGNORED;
    cbar.dstQueueFamilyIndex            = VK_QUEUE_FAMILY_IGNORED;
    cbar.image                          = vk->dummy_cube_img;
    cbar.subresourceRange.aspectMask    = VK_IMAGE_ASPECT_COLOR_BIT;
    cbar.subresourceRange.levelCount    = 1;
    cbar.subresourceRange.layerCount    = 6;
    cbar.dstAccessMask                  = VK_ACCESS_TRANSFER_WRITE_BIT;
    vk->vkCmdPipelineBarrier(vk->cmd_buf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &cbar);

    reg.imageSubresource.layerCount = 6;
    vk->vkCmdCopyBufferToImage(vk->cmd_buf, vk->tex_staging.buf, vk->dummy_cube_img,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);

    cbar.oldLayout     = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    cbar.newLayout     = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    cbar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    cbar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vk->vkCmdPipelineBarrier(vk->cmd_buf, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &cbar);

    vk->vkEndCommandBuffer(vk->cmd_buf);
    vk->vkResetFences(vk->device, 1, &vk->fence);
    VkSubmitInfo si       = { 0 };
    si.sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers    = &vk->cmd_buf;
    vk->vkQueueSubmit(vk->queue, 1, &si, vk->fence);
    vk->vkWaitForFences(vk->device, 1, &vk->fence, VK_TRUE, UINT64_MAX);
    return 1;
}

radeon_vk_t *
radeon_vk_init(radeon_t *dev)
{
    perf_capture_record_radeon_vk_info("Vulkan init failed / software fallback", 0, 0, 0);
    radeon_vk_t *vk = calloc(1, sizeof(radeon_vk_t));
    if (!vk)
        return NULL;
    vk->dev = dev;

#    ifdef _WIN32
    HMODULE mod = LoadLibraryA("vulkan-1.dll");
    if (!mod) {
        radeon_log("RADEON VK: vulkan-1.dll not found, 3D disabled\n");
        free(vk);
        return NULL;
    }
    vk->lib                       = (void *) mod;
    vk->pfn_vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr) (void *) GetProcAddress(mod, "vkGetInstanceProcAddr");
#    else
    void *mod = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!mod)
        mod = dlopen("libvulkan.1.dylib", RTLD_NOW | RTLD_LOCAL);
    if (!mod) {
        radeon_log("RADEON VK: libvulkan not found, 3D disabled\n");
        free(vk);
        return NULL;
    }
    vk->lib                       = mod;
    vk->pfn_vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr) dlsym(mod, "vkGetInstanceProcAddr");
#    endif

    if (!vk->pfn_vkGetInstanceProcAddr) {
        radeon_vk_close(vk);
        return NULL;
    }

#    define LOAD_GLOBAL(fn)                                                              \
        vk->fn = (PFN_##fn) vk->pfn_vkGetInstanceProcAddr(VK_NULL_HANDLE, #fn);          \
        if (!vk->fn) {                                                                   \
            radeon_log("RADEON VK: missing global proc %s\n", #fn);                      \
            radeon_vk_close(vk);                                                         \
            return NULL;                                                                 \
        }
    RVK_GLOBAL_FUNCS(LOAD_GLOBAL)
#    undef LOAD_GLOBAL

    VkApplicationInfo ai  = { 0 };
    ai.sType              = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName   = "86Box Radeon R100";
    ai.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    ai.apiVersion         = VK_API_VERSION_1_1;

    VkInstanceCreateInfo ici = { 0 };
    ici.sType                = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo     = &ai;

    if (vk->vkCreateInstance(&ici, NULL, &vk->instance) != VK_SUCCESS) {
        radeon_log("RADEON VK: vkCreateInstance failed\n");
        radeon_vk_close(vk);
        return NULL;
    }

#    define LOAD_INST(fn)                                                                \
        vk->fn = (PFN_##fn) vk->pfn_vkGetInstanceProcAddr(vk->instance, #fn);            \
        if (!vk->fn) {                                                                   \
            radeon_log("RADEON VK: missing instance proc %s\n", #fn);                    \
            radeon_vk_close(vk);                                                         \
            return NULL;                                                                 \
        }
    RVK_INST_FUNCS(LOAD_INST)
#    undef LOAD_INST

    uint32_t dev_cnt = 0;
    vk->vkEnumeratePhysicalDevices(vk->instance, &dev_cnt, NULL);
    if (dev_cnt == 0u) {
        radeon_log("RADEON VK: no Vulkan physical devices found\n");
        radeon_vk_close(vk);
        return NULL;
    }
    if (dev_cnt > 16u)
        dev_cnt = 16u;
    VkPhysicalDevice devs[16];
    vk->vkEnumeratePhysicalDevices(vk->instance, &dev_cnt, devs);

    /* Pick discrete GPU first, otherwise first device with a graphics queue */
    int best_idx = -1;
    int best_score = -1;
    for (uint32_t i = 0; i < dev_cnt; i++) {
        VkPhysicalDeviceProperties props;
        vk->vkGetPhysicalDeviceProperties(devs[i], &props);

        uint32_t qf_cnt = 0;
        vk->vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qf_cnt, NULL);
        if (qf_cnt == 0u)
            continue;
        if (qf_cnt > 32u)
            qf_cnt = 32u;
        VkQueueFamilyProperties qfps[32];
        vk->vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qf_cnt, qfps);

        int has_gfx = 0;
        for (uint32_t q = 0; q < qf_cnt; q++) {
            if (qfps[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                has_gfx = 1;
                break;
            }
        }
        if (!has_gfx)
            continue;

        int score = 1;
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
            score = 100;
        else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
            score = 50;

        if (score > best_score) {
            best_score = score;
            best_idx   = (int) i;
        }
    }

    if (best_idx < 0) {
        radeon_log("RADEON VK: no graphics-capable Vulkan GPU found\n");
        radeon_vk_close(vk);
        return NULL;
    }

    vk->phys_dev = devs[best_idx];
    vk->vkGetPhysicalDeviceProperties(vk->phys_dev, &vk->phys_props);
    vk->vkGetPhysicalDeviceFeatures(vk->phys_dev, &vk->phys_feats);
    vk->vkGetPhysicalDeviceMemoryProperties(vk->phys_dev, &vk->mem_props);

    uint32_t qf_cnt = 0;
    vk->vkGetPhysicalDeviceQueueFamilyProperties(vk->phys_dev, &qf_cnt, NULL);
    if (qf_cnt > 32u)
        qf_cnt = 32u;
    VkQueueFamilyProperties qfps[32];
    vk->vkGetPhysicalDeviceQueueFamilyProperties(vk->phys_dev, &qf_cnt, qfps);
    vk->queue_family = 0;
    for (uint32_t q = 0; q < qf_cnt; q++) {
        if (qfps[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            vk->queue_family = q;
            break;
        }
    }

    VkPhysicalDeviceFeatures enable_feats = { 0 };
    if (vk->phys_feats.shaderClipDistance)
        enable_feats.shaderClipDistance = VK_TRUE;
    if (vk->phys_feats.textureCompressionBC) {
        enable_feats.textureCompressionBC = VK_TRUE;
        vk->bc_supported                  = 1;
    }
    if (vk->phys_feats.samplerAnisotropy) {
        enable_feats.samplerAnisotropy = VK_TRUE;
        vk->aniso_supported            = 1;
    }

    float                   q_prio = 1.0f;
    VkDeviceQueueCreateInfo dqci   = { 0 };
    dqci.sType                     = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    dqci.queueFamilyIndex          = vk->queue_family;
    dqci.queueCount                = 1;
    dqci.pQueuePriorities          = &q_prio;

    VkDeviceCreateInfo dci   = { 0 };
    dci.sType                = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos    = &dqci;
    dci.pEnabledFeatures     = &enable_feats;

    if (vk->vkCreateDevice(vk->phys_dev, &dci, NULL, &vk->device) != VK_SUCCESS) {
        radeon_log("RADEON VK: vkCreateDevice failed\n");
        radeon_vk_close(vk);
        return NULL;
    }

#    define LOAD_DEV(fn)                                                                 \
        vk->fn = (PFN_##fn) vk->vkGetDeviceProcAddr(vk->device, #fn);                    \
        if (!vk->fn) {                                                                   \
            radeon_log("RADEON VK: missing device proc %s\n", #fn);                      \
            radeon_vk_close(vk);                                                         \
            return NULL;                                                                 \
        }
    RVK_DEV_FUNCS(LOAD_DEV)
#    undef LOAD_DEV

    vk->vkGetDeviceQueue(vk->device, vk->queue_family, 0, &vk->queue);

    /* Double-buffered command pools, buffers & fences for async GPU submission */
    VkCommandPoolCreateInfo cpci = { 0 };
    cpci.sType                   = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags                   = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cpci.queueFamilyIndex        = vk->queue_family;

    VkFenceCreateInfo fci = { 0 };
    fci.sType             = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;

    for (uint32_t s = 0; s < 2u; s++) {
        if (vk->vkCreateCommandPool(vk->device, &cpci, NULL, &vk->cmd_pools[s]) != VK_SUCCESS) {
            radeon_vk_close(vk);
            return NULL;
        }
        VkCommandBufferAllocateInfo cbai = { 0 };
        cbai.sType                       = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool                 = vk->cmd_pools[s];
        cbai.level                       = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount          = 1;
        if (vk->vkAllocateCommandBuffers(vk->device, &cbai, &vk->cmd_bufs[s]) != VK_SUCCESS) {
            radeon_vk_close(vk);
            return NULL;
        }
        if (vk->vkCreateFence(vk->device, &fci, NULL, &vk->fences[s]) != VK_SUCCESS) {
            radeon_vk_close(vk);
            return NULL;
        }
    }
    vk->cur_slot = 0u;
    vk->cmd_pool = vk->cmd_pools[0];
    vk->cmd_buf  = vk->cmd_bufs[0];
    vk->fence    = vk->fences[0];

    /* Shader modules */
    VkShaderModuleCreateInfo smci = { 0 };
    smci.sType                    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize                 = dev->is_r200 ? sizeof(radeon_r200_vs_spv) : sizeof(radeon_vs_spv);
    smci.pCode                    = dev->is_r200 ? radeon_r200_vs_spv : radeon_vs_spv;
    if (vk->vkCreateShaderModule(vk->device, &smci, NULL, &vk->vs_mod) != VK_SUCCESS) {
        radeon_vk_close(vk);
        return NULL;
    }
    smci.codeSize = dev->is_r200 ? sizeof(radeon_r200_fs_spv) : sizeof(radeon_fs_spv);
    smci.pCode    = dev->is_r200 ? radeon_r200_fs_spv : radeon_fs_spv;
    if (vk->vkCreateShaderModule(vk->device, &smci, NULL, &vk->fs_mod) != VK_SUCCESS) {
        radeon_vk_close(vk);
        return NULL;
    }

    /* Descriptor set layout & pool */
    VkDescriptorSetLayoutBinding bindings[3];
    memset(bindings, 0, sizeof(bindings));
    bindings[0].binding         = 0;
    bindings[0].descriptorType  = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags      = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[1].binding         = 1;
    bindings[1].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[1].descriptorCount = dev->is_r200 ? 6u : 3u;
    bindings[1].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[2].binding         = 2;
    bindings[2].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[2].descriptorCount = 6u;
    bindings[2].stageFlags      = VK_SHADER_STAGE_FRAGMENT_BIT;

    VkDescriptorSetLayoutCreateInfo dslci = { 0 };
    dslci.sType                           = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount                    = dev->is_r200 ? 3u : 2u;
    dslci.pBindings                       = bindings;
    if (vk->vkCreateDescriptorSetLayout(vk->device, &dslci, NULL, &vk->desc_layout) != VK_SUCCESS) {
        radeon_vk_close(vk);
        return NULL;
    }

    VkDescriptorPoolSize psizes[2] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, RVK_MAX_DESC_SETS },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, RVK_MAX_DESC_SETS * (dev->is_r200 ? 12u : 3u) }
    };
    VkDescriptorPoolCreateInfo dpci = { 0 };
    dpci.sType                      = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets                    = RVK_MAX_DESC_SETS;
    dpci.poolSizeCount              = 2;
    dpci.pPoolSizes                 = psizes;
    for (uint32_t s = 0; s < 2u; s++) {
        if (vk->vkCreateDescriptorPool(vk->device, &dpci, NULL, &vk->desc_pools[s]) != VK_SUCCESS) {
            radeon_vk_close(vk);
            return NULL;
        }
    }

    vk->pass_bufs = (rvk_pass_buf_t *) calloc(RVK_DRAW_BUFS, sizeof(rvk_pass_buf_t));
    if (!vk->pass_bufs) {
        radeon_vk_close(vk);
        return NULL;
    }
    vk->cur_pass_buf = 0u;
    vk->draws        = vk->pass_bufs[0].draws;
    vk->tex_uploads  = vk->pass_bufs[0].tex_uploads;

    VkPipelineLayoutCreateInfo plci = { 0 };
    plci.sType                      = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount             = 1;
    plci.pSetLayouts                = &vk->desc_layout;
    if (vk->vkCreatePipelineLayout(vk->device, &plci, NULL, &vk->pipe_layout) != VK_SUCCESS) {
        radeon_vk_close(vk);
        return NULL;
    }

    /* Depth/Stencil format selection (D32_SFLOAT_S8_UINT preferred) */
    VkFormatProperties fp;
    vk->vkGetPhysicalDeviceFormatProperties(vk->phys_dev, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
    if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
        vk->depth_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
    else
        vk->depth_fmt = VK_FORMAT_D24_UNORM_S8_UINT;

    /* Render pass (LOAD/STORE both color & depth/stencil) */
    VkAttachmentDescription atts[2];
    memset(atts, 0, sizeof(atts));
    atts[0].format         = VK_FORMAT_B8G8R8A8_UNORM;
    atts[0].samples        = VK_SAMPLE_COUNT_1_BIT;
    atts[0].loadOp         = VK_ATTACHMENT_LOAD_OP_LOAD;
    atts[0].storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
    atts[0].stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[0].initialLayout  = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    atts[0].finalLayout    = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    atts[1].format         = vk->depth_fmt;
    atts[1].samples        = VK_SAMPLE_COUNT_1_BIT;
    atts[1].loadOp         = VK_ATTACHMENT_LOAD_OP_LOAD;
    atts[1].storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
    atts[1].stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_LOAD;
    atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[1].initialLayout  = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    atts[1].finalLayout    = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference dref = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };

    VkSubpassDescription sub    = { 0 };
    sub.pipelineBindPoint       = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount    = 1;
    sub.pColorAttachments       = &cref;
    sub.pDepthStencilAttachment = &dref;

    VkRenderPassCreateInfo rpci = { 0 };
    rpci.sType                  = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount        = 2;
    rpci.pAttachments           = atts;
    rpci.subpassCount           = 1;
    rpci.pSubpasses             = &sub;
    if (vk->vkCreateRenderPass(vk->device, &rpci, NULL, &vk->render_pass) != VK_SUCCESS) {
        radeon_vk_close(vk);
        return NULL;
    }

    /* Streaming & staging buffers:
       - Prefer DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT (ReBAR VRAM) for
         streaming buffers (vb, ib, ubo, tex_staging) so the GPU reads geometry &
         uniforms at full VRAM bandwidth (HOST_CACHED causes 4x higher GPU shader
         fetch latency on 33K draws/s!).
       - Prefer HOST_CACHED for RT readback buffers so CPU readback runs at
         full system RAM bandwidth. */
    VkMemoryPropertyFlags host_coh    = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkMemoryPropertyFlags host_rebar  = host_coh | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    VkMemoryPropertyFlags host_cached = host_coh | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    int                   rt_cached   = 0;
    int                   vb_rebar    = 0;
    uint32_t vb_buf_sz  = dev->is_r200 ? RVK_R200_VB_SIZE : RVK_VB_SIZE;
    uint32_t ubo_buf_sz = dev->is_r200 ? RVK_R200_UBO_SIZE : RVK_UBO_SIZE;
    if (!rvk_create_buf(vk, vb_buf_sz, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, host_rebar, host_coh, &vk->vb, &vb_rebar)
        || !rvk_create_buf(vk, RVK_IB_SIZE, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, host_rebar, host_coh, &vk->ib, NULL)
        || !rvk_create_buf(vk, ubo_buf_sz, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, host_rebar, host_coh, &vk->ubo, NULL)
        || !rvk_create_buf(vk, RVK_TEX_STAGING_SIZE, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host_rebar, host_coh, &vk->tex_staging, NULL)
        || !rvk_create_buf(vk, RVK_MAX_RT_W * RVK_MAX_RT_H * 4u,
                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           host_cached, host_coh, &vk->rt_color_staging[0], &rt_cached)
        || !rvk_create_buf(vk, RVK_MAX_RT_W * RVK_MAX_RT_H * 4u,
                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           host_cached, host_coh, &vk->rt_color_staging[1], NULL)
        || !rvk_create_buf(vk, RVK_MAX_RT_W * RVK_MAX_RT_H * 4u,
                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           host_cached, host_coh, &vk->rt_depth_staging, NULL)
        || !rvk_create_buf(vk, RVK_MAX_RT_W * RVK_MAX_RT_H,
                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           host_cached, host_coh, &vk->rt_stencil_staging, NULL)) {
        radeon_log("RADEON VK: failed to allocate streaming/staging buffers\n");
        radeon_vk_close(vk);
        return NULL;
    }

    uint32_t min_ubo = (uint32_t) vk->phys_props.limits.minUniformBufferOffsetAlignment;
    uint32_t ubo_sz  = dev->is_r200 ? (uint32_t) sizeof(rvk_r200_ubo_t) : (uint32_t) sizeof(rvk_ubo_t);
    vk->ubo_stride   = rvk_align_up(ubo_sz, min_ubo ? min_ubo : 256u);

    if (!rvk_create_dummy_texture(vk)) {
        radeon_vk_close(vk);
        return NULL;
    }

    /* Populate static binding-1 default attributes in vb[0..95] for 32-byte vtx32 / R200 compact pipelines */
    {
        static const float vtx32_defs[24] = {
            0.0f, 0.0f, 1.0f, 0.0f, /* offset  0: R100 def_norm */
            0.0f, 0.0f, 0.0f, 1.0f, /* offset 16: def_spec / R200 COLOR1..3, TEX2..5, POS1 */
            0.0f, 0.0f, 1.0f, 1.0f, /* offset 32: R100 def_tc2 */
            1.0f, 0.0f, 0.0f, 0.0f, /* offset 48: def_weights / R200 WEIGHTS, PTSZ */
            1.0f, 0.0f, 0.0f, 1.0f, /* offset 64: R200 DISCRETE_FOG */
            0.0f, 0.0f, 1.0f, 1.0f  /* offset 80: R200 NORM0 */
        };
        rvk_copy_wc(vk->vb.mapped, vtx32_defs, sizeof(vtx32_defs));
        rvk_reset_ring_for_slot(vk, 0u);
    }

    VkFormatProperties bgra_fp;
    vk->vkGetPhysicalDeviceFormatProperties(vk->phys_dev, VK_FORMAT_B8G8R8A8_UNORM, &bgra_fp);
    vk->bgra_vtx_supported = !!(bgra_fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT);
    dev->r3d.vk_bgra_vtx   = vk->bgra_vtx_supported;

    /* Optional 1:1 persistent GPU mirror of guest VRAM for zero-copy static VBs across frames. */
    int      vram_buf_rebar = 0;
    uint32_t vram_mirror_sz = dev->vram_size;
    if (vram_mirror_sz > RADEON_LFB_SIZE_128MB)
        vram_mirror_sz = RADEON_LFB_SIZE_128MB;
    if (vram_mirror_sz > 0u) {
        rvk_create_buf(vk, vram_mirror_sz,
                       VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                       host_rebar, host_coh, &vk->vram_buf, &vram_buf_rebar);
    }
    for (uint32_t i = 0; i < RADEON_VRAM_MAX_BLOCKS; i++) {
        vk->vram_synced_gen[i]       = UINT32_MAX;
        vk->vram_block_used_batch[i] = 0u;
    }

    rvk_init_luts();
    rvk_tex_hash_rebuild(vk);

    /* Load persisted Vulkan pipeline cache from VM directory (accelerates both
       in-session shader reuse and cross-session pipeline creation). */
    size_t pcache_loaded = 0u;
    void  *pcache_init   = NULL;
    if (usr_path[0] != '\0') {
        size_t      ulen  = strlen(usr_path);
        const char *sep   = (ulen > 0u && (usr_path[ulen - 1u] == '/' || usr_path[ulen - 1u] == '\\')) ? "" : "/";
        const char *fname = dev->is_r200 ? "radeon_r200_vk_pipes.bin" : "radeon_r100_vk_pipes.bin";
        snprintf(vk->pipe_cache_path, sizeof(vk->pipe_cache_path), "%s%s%s", usr_path, sep, fname);
        FILE *fp = plat_fopen(vk->pipe_cache_path, "rb");
        if (fp) {
            if (fseek(fp, 0, SEEK_END) == 0) {
                long fsz = ftell(fp);
                if (fsz > 0 && fsz <= 32L * 1024L * 1024L && fseek(fp, 0, SEEK_SET) == 0) {
                    pcache_init = malloc((size_t) fsz);
                    if (pcache_init && fread(pcache_init, 1u, (size_t) fsz, fp) == (size_t) fsz) {
                        pcache_loaded = (size_t) fsz;
                    } else {
                        free(pcache_init);
                        pcache_init = NULL;
                    }
                }
            }
            fclose(fp);
        }
    }
    {
        VkPipelineCacheCreateInfo pcci = { 0 };
        pcci.sType                     = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
        pcci.initialDataSize           = pcache_loaded;
        pcci.pInitialData              = pcache_init;
        if (vk->vkCreatePipelineCache(vk->device, &pcci, NULL, &vk->pipe_cache) != VK_SUCCESS) {
            pcci.initialDataSize = 0u;
            pcci.pInitialData    = NULL;
            pcache_loaded        = 0u;
            vk->vkCreatePipelineCache(vk->device, &pcci, NULL, &vk->pipe_cache);
        }
        free(pcache_init);
    }

    vk->worker_wake_ev = thread_create_event();
    vk->worker_done_ev = thread_create_event();
    if (vk->worker_wake_ev && vk->worker_done_ev)
        vk->worker_thread = thread_create_named(rvk_worker_main, vk, "radeon_vk");

    vk->batch_id   = 1u;
    vk->cur_rt_idx = -1;
    vk->ready      = 1;
    perf_capture_record_radeon_vk_info(vk->phys_props.deviceName,
                                       vk->phys_props.apiVersion,
                                       vk->phys_props.driverVersion, 1);
    pclog("RADEON VK: initialized on %s (API %u.%u.%u, BC=%d, aniso=%d, bgra_vtx=%d, vram_buf=%d(rebar=%d), worker=%d, rebar=%d, cached_rb=%d, ubo_stride=%u, pcache=%uKB)\n",
          vk->phys_props.deviceName,
          VK_VERSION_MAJOR(vk->phys_props.apiVersion),
          VK_VERSION_MINOR(vk->phys_props.apiVersion),
          VK_VERSION_PATCH(vk->phys_props.apiVersion),
          vk->bc_supported, vk->aniso_supported, vk->bgra_vtx_supported,
          vk->vram_buf.buf != VK_NULL_HANDLE, vram_buf_rebar,
          vk->worker_thread != NULL, vb_rebar, rt_cached, vk->ubo_stride,
          (unsigned) (pcache_loaded / 1024u));
    return vk;
}

void
radeon_vk_reset(radeon_vk_t *vk)
{
    if (!vk || !vk->ready)
        return;

    rvk_worker_wait_idle(vk);
    vk->vkDeviceWaitIdle(vk->device);
    vk->cmd_recording      = 0;
    vk->w_cmd_recording[0] = 0;
    vk->w_cmd_recording[1] = 0;
    vk->inflight           = 0;
    vk->inflight_batch_id  = 0u;
    vk->inflight_job_seq   = 0u;
    vk->inflight_has_rb    = 0;
    if (vk->pass_bufs) {
        for (uint32_t i = 0; i < RVK_DRAW_BUFS; i++)
            vk->pass_bufs[i].busy_seq = 0u;
        vk->cur_pass_buf = 0u;
        vk->draws        = vk->pass_bufs[0].draws;
        vk->tex_uploads  = vk->pass_bufs[0].tex_uploads;
    }
    for (uint32_t i = 0; i < RADEON_VRAM_MAX_BLOCKS; i++) {
        vk->vram_synced_gen[i]       = UINT32_MAX;
        vk->vram_block_used_batch[i] = 0u;
    }
    if (vk->dev) {
        radeon_display_scanout_wait(vk->dev);
        vk->dev->scan_frame_active       = 0;
        vk->dev->r3d.async_rb_pending    = 0;
        vk->dev->r3d.direct_fb[0].valid  = 0;
        vk->dev->r3d.direct_fb[1].valid  = 0;
    }
    vk->dfb_render_gen[0]  = 0u;
    vk->dfb_render_gen[1]  = 0u;
    vk->dset_dirty[0]      = 1;
    vk->dset_dirty[1]      = 1;
    memset(vk->dset_cache, 0, sizeof(vk->dset_cache));
    vk->desc_sets_used[0]  = 0;
    vk->desc_sets_used[1]  = 0;
    vk->has_last_pipe_raw  = 0;
    vk->num_draws          = 0;
    vk->num_tex_uploads    = 0;
    rvk_reset_ring_for_slot(vk, 0u);
    vk->batch_uses_depth   = 0;
    vk->batch_writes_depth = 0;
    vk->gpu_color_valid    = 0;
    vk->vram_dirty         = 0;
    vk->gpu_depth_valid    = 0;
    vk->depth_layout_ready = 0;
    rvk_save_cur_rt(vk);
    vk->rt_dirty_mask[0]        = 0u;
    vk->rt_dirty_mask[1]        = 0u;
    vk->rt_live_mask[0]         = 0u;
    vk->rt_live_mask[1]         = 0u;
    vk->rt_exact_bloom          = 0u;
    radeon_vk_live_rt_2mb_mask  = 0u;
    radeon_vk_dirty_rt_2mb_mask = 0u;
    for (uint32_t i = 0; i < RVK_MAX_RT_SLOTS; i++) {
        vk->rt_slots[i].gpu_color_valid    = 0;
        vk->rt_slots[i].vram_dirty         = 0;
        vk->rt_slots[i].gpu_depth_valid    = 0;
        vk->rt_slots[i].depth_layout_ready = 0;
        vk->rt_slots[i].pending_fc         = 0;
        vk->rt_slots[i].render_gen         = 0u;
    }
    memset(vk->pending_zb, 0, sizeof(vk->pending_zb));
    for (uint32_t i = 0; i < RVK_MAX_GPU_CUBES; i++)
        rvk_destroy_gpu_cube(vk, &vk->gpu_cubes[i]);
    vk->pvs_scan_gen = UINT32_MAX;

    for (uint32_t i = 0; i < RVK_MAX_TEX_CACHE; i++)
        rvk_free_tex_entry(vk, &vk->tex_cache[i]);
    rvk_tex_hash_rebuild(vk);
    vk->has_last_ubo = 0;
    vk->batch_id++;
}

void
radeon_vk_close(radeon_vk_t *vk)
{
    if (!vk)
        return;

    radeon_vk_live_rt_2mb_mask  = 0u;
    radeon_vk_dirty_rt_2mb_mask = 0u;
    rvk_worker_destroy(vk);

    if (vk->dev) {
        radeon_display_scanout_wait(vk->dev);
        vk->dev->scan_frame_active       = 0;
        vk->dev->r3d.async_rb_pending    = 0;
        vk->dev->r3d.direct_fb[0].valid  = 0;
        vk->dev->r3d.direct_fb[1].valid  = 0;
    }
    if (vk->device) {
        if (vk->vkDeviceWaitIdle)
            vk->vkDeviceWaitIdle(vk->device);

        for (uint32_t i = 0; i < RVK_MAX_TEX_CACHE; i++)
            rvk_free_tex_entry(vk, &vk->tex_cache[i]);

        for (uint32_t i = 0; i < vk->num_pipes; i++)
            vk->vkDestroyPipeline(vk->device, vk->pipes[i].pipe, NULL);
        if (vk->pipe_cache) {
            if (vk->pipe_cache_dirty && vk->pipe_cache_path[0] != '\0' && vk->vkGetPipelineCacheData) {
                size_t csz = 0u;
                if (vk->vkGetPipelineCacheData(vk->device, vk->pipe_cache, &csz, NULL) == VK_SUCCESS
                    && csz > 0u && csz <= 32u * 1024u * 1024u) {
                    void *cbuf = malloc(csz);
                    if (cbuf) {
                        if (vk->vkGetPipelineCacheData(vk->device, vk->pipe_cache, &csz, cbuf) == VK_SUCCESS) {
                            char tmp_path[1300];
                            snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", vk->pipe_cache_path);
                            FILE *fp = plat_fopen(tmp_path, "wb");
                            if (fp) {
                                int ok = (fwrite(cbuf, 1u, csz, fp) == csz);
                                fclose(fp);
                                if (ok) {
#    ifdef _WIN32
                                    MoveFileExA(tmp_path, vk->pipe_cache_path, MOVEFILE_REPLACE_EXISTING);
#    else
                                    rename(tmp_path, vk->pipe_cache_path);
#    endif
                                } else {
                                    remove(tmp_path);
                                }
                            }
                        }
                        free(cbuf);
                    }
                }
            }
            vk->vkDestroyPipelineCache(vk->device, vk->pipe_cache, NULL);
        }
        for (uint32_t i = 0; i < vk->num_samplers; i++)
            vk->vkDestroySampler(vk->device, vk->samplers[i].sampler, NULL);

        for (uint32_t i = 0; i < RVK_MAX_GPU_CUBES; i++)
            rvk_destroy_gpu_cube(vk, &vk->gpu_cubes[i]);
        rvk_destroy_rt(vk);

        if (vk->dummy_sampler)
            vk->vkDestroySampler(vk->device, vk->dummy_sampler, NULL);
        if (vk->dummy_cube_view)
            vk->vkDestroyImageView(vk->device, vk->dummy_cube_view, NULL);
        if (vk->dummy_cube_img)
            vk->vkDestroyImage(vk->device, vk->dummy_cube_img, NULL);
        if (vk->dummy_cube_mem)
            vk->vkFreeMemory(vk->device, vk->dummy_cube_mem, NULL);
        if (vk->dummy_view)
            vk->vkDestroyImageView(vk->device, vk->dummy_view, NULL);
        if (vk->dummy_img)
            vk->vkDestroyImage(vk->device, vk->dummy_img, NULL);
        if (vk->dummy_mem)
            vk->vkFreeMemory(vk->device, vk->dummy_mem, NULL);

        rvk_destroy_buf(vk, &vk->vram_buf);
        rvk_destroy_buf(vk, &vk->vb);
        rvk_destroy_buf(vk, &vk->ib);
        rvk_destroy_buf(vk, &vk->ubo);
        rvk_destroy_buf(vk, &vk->tex_staging);
        rvk_destroy_buf(vk, &vk->rt_color_staging[0]);
        rvk_destroy_buf(vk, &vk->rt_color_staging[1]);
        rvk_destroy_buf(vk, &vk->rt_depth_staging);
        rvk_destroy_buf(vk, &vk->rt_stencil_staging);

        if (vk->render_pass)
            vk->vkDestroyRenderPass(vk->device, vk->render_pass, NULL);
        if (vk->pipe_layout)
            vk->vkDestroyPipelineLayout(vk->device, vk->pipe_layout, NULL);
        for (uint32_t s = 0; s < 2u; s++) {
            if (vk->desc_pools[s])
                vk->vkDestroyDescriptorPool(vk->device, vk->desc_pools[s], NULL);
        }
        if (vk->desc_layout)
            vk->vkDestroyDescriptorSetLayout(vk->device, vk->desc_layout, NULL);
        if (vk->vs_mod)
            vk->vkDestroyShaderModule(vk->device, vk->vs_mod, NULL);
        if (vk->fs_mod)
            vk->vkDestroyShaderModule(vk->device, vk->fs_mod, NULL);
        for (uint32_t s = 0; s < 2u; s++) {
            if (vk->fences[s])
                vk->vkDestroyFence(vk->device, vk->fences[s], NULL);
            if (vk->cmd_pools[s])
                vk->vkDestroyCommandPool(vk->device, vk->cmd_pools[s], NULL);
        }
        if (vk->vkDestroyDevice)
            vk->vkDestroyDevice(vk->device, NULL);
    }

    if (vk->instance && vk->vkDestroyInstance)
        vk->vkDestroyInstance(vk->instance, NULL);

    if (vk->lib) {
#    ifdef _WIN32
        FreeLibrary((HMODULE) vk->lib);
#    else
        dlclose(vk->lib);
#    endif
    }

    free(vk->pass_bufs);
    free(vk);
}

#else /* !RADEON_HAVE_VULKAN */

struct radeon_vk_t *
radeon_vk_init(UNUSED(radeon_t *dev))
{
    perf_capture_record_radeon_vk_info("built without Vulkan headers", 0, 0, 0);
    return NULL;
}

void
radeon_vk_close(UNUSED(struct radeon_vk_t *vk))
{
}

void
radeon_vk_reset(UNUSED(struct radeon_vk_t *vk))
{
}

void *
radeon_vk_try_reserve_vb(UNUSED(radeon_t *dev), UNUSED(uint32_t max_verts),
                         UNUSED(uint32_t vtx_stride), UNUSED(uint32_t max_indices))
{
    return NULL;
}

void
radeon_vk_copy_wc(void *dst, const void *src, size_t bytes)
{
    memcpy(dst, src, bytes);
}

void
radeon_vk_draw(UNUSED(radeon_t *dev), UNUSED(uint32_t prim_type), UNUSED(int tcl_en),
               UNUSED(int compact_vtx), UNUSED(const void *verts), UNUSED(uint32_t num_verts),
               UNUSED(const uint16_t *indices), UNUSED(uint32_t num_indices), UNUSED(int32_t vtx_bias))
{
}

void
radeon_vk_flush(UNUSED(radeon_t *dev))
{
}

void
radeon_vk_flush_host_rt(UNUSED(radeon_t *dev))
{
}

void
radeon_vk_flush_vram(UNUSED(radeon_t *dev))
{
}

void
radeon_vk_flush_target_vram(UNUSED(radeon_t *dev), UNUSED(uint32_t target_mc))
{
}

void
radeon_vk_flush_target_vram_async(UNUSED(radeon_t *dev), UNUSED(uint32_t target_mc))
{
}

void
radeon_vk_sync_vram_range(UNUSED(radeon_t *dev), UNUSED(uint32_t mc_start), UNUSED(uint32_t mc_end))
{
}

void
radeon_vk_sync_and_invalidate_vram_range(UNUSED(radeon_t *dev), UNUSED(uint32_t mc_start), UNUSED(uint32_t mc_end))
{
}

void
radeon_vk_finish_async(UNUSED(radeon_t *dev))
{
}

void
radeon_vk_materialize_direct_fb(UNUSED(radeon_t *dev))
{
}

void
radeon_vk_materialize_direct_fb_slot(UNUSED(radeon_t *dev), UNUSED(int slot))
{
}

void
radeon_vk_invalidate_mc(UNUSED(radeon_t *dev), UNUSED(uint32_t mc_start), UNUSED(uint32_t mc_end))
{
}

int
radeon_vk_try_slot_fast_clear(UNUSED(radeon_t *dev), UNUSED(uint32_t dst_mc), UNUSED(uint32_t dst_pitch),
                              UNUSED(int bpp), UNUSED(int w), UNUSED(int h), UNUSED(uint32_t clr))
{
    return 0;
}

int
radeon_vk_try_gpu_blit(UNUSED(radeon_t *dev), UNUSED(uint32_t src_mc), UNUSED(uint32_t src_pitch),
                       UNUSED(int sx), UNUSED(int sy), UNUSED(uint32_t dst_mc), UNUSED(uint32_t dst_pitch),
                       UNUSED(int dx), UNUSED(int dy), UNUSED(int w), UNUSED(int h), UNUSED(int bpp))
{
    return 0;
}

int
radeon_vk_has_pending_draws(UNUSED(const radeon_t *dev))
{
    return 0;
}

int
radeon_vk_prepare_depth_fast_clear(UNUSED(radeon_t *dev))
{
    return 0;
}

void
radeon_vk_arm_depth_fast_clear(UNUSED(radeon_t *dev), UNUSED(uint32_t zb_off), UNUSED(int mode),
                               UNUSED(uint32_t val), UNUSED(float z), UNUSED(uint32_t stencil))
{
}

void
radeon_vk_perf_pflip(UNUSED(radeon_t *dev))
{
}

void
radeon_vk_perf_vsync(UNUSED(radeon_t *dev))
{
}

#endif /* RADEON_HAVE_VULKAN */
