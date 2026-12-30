#pragma once
#include "vk.h"

typedef struct {
    VkImage color, depth, motion, output;
    VkFormat color_format;
    uint32_t w, h, ow, oh;
    float jitter[2], dt_ms, near_z, far_z, fov_y, sharpness;
    bool reset, ml, hdr;
} Fsr3Frame;
typedef struct {
    VkImage depth, motion;
    uint32_t w, h;
    float jitter[2], dt_ms, near_z, far_z, fov_y;
    bool reset;
} FgFrame;
#ifdef _WIN32
void vk_fsr3_init(void);
bool vk_fsr3_available(void);
bool vk_fsr4_available(void);
void vk_fsr3_release(void); // caller must wait for the last dispatch's submission
void vk_fsr3_eye(int eye);  // (stereo 3D: the history of eye 0 or 1 from here on)
bool vk_fsr3_dispatch(VkCommandBuffer cb, const Fsr3Frame *frame);

// FSR frame generation (AMD's frame generation swapchain, Vulkan): one generated frame between each two the game
// renders. Its swapchain replaces ours (device.c routes the swapchain calls here while it is active); each rendered
// frame's depth and motion vectors are handed over by the temporal upscaler (dlss_probe.c).
bool vk_fg_wanted(void);     // the setting on, an upscaler on, the runtime and queues there
bool vk_fg_active(void);     // our swapchain is the frame generation one
VkResult vk_fg_swapchain(const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR *sc);  // create, or recreate in place
void vk_fg_teardown(VkSwapchainKHR *sc);  // back to a plain swapchain (*sc: none; the caller creates one)
VkResult vk_fg_get_images(VkSwapchainKHR sc, uint32_t *n, VkImage *images);
VkResult vk_fg_acquire(VkSwapchainKHR sc, VkSemaphore sem, uint32_t *image);
void vk_fg_set_hdr_metadata(VkSwapchainKHR sc, const VkHdrMetadataEXT *meta);
VkResult vk_fg_present(VkQueue q, const VkPresentInfoKHR *pi);  // (queue lock held)
void vk_fg_prepare(VkCommandBuffer cb, const FgFrame *f);
void vk_fg_plain(VkCommandBuffer cb, VkImage image);  // this frame's picture without the HUD and overlays (exec.c)
void vk_fg_wait(void);  // its presents done (before vkDeviceWaitIdle)
#elif defined(__PROSPERO__)  // (FSR 3.1 and its frame generation built from AMD's source: fsr3_ps5.cpp)
typedef struct {  // a frame's finished pictures, all w x h
    VkImage color, hudless, output;  // with the HUD, without it, the generated frame
    VkFormat color_format, format;   // color's; hudless's and output's
    uint32_t w, h;
} FgPictures;
bool vk_fg_wanted(void);  // the setting on and its conditions met (an upscaler, 60 FPS, SDR)
void vk_fg_prepare(VkCommandBuffer cb, const FgFrame *f);
bool vk_fg_generate(VkCommandBuffer cb, const FgPictures *p, uint64_t frame);
double vk_fg_gpu_ms(double *max);
bool vk_fsr3_available(void);
void vk_fsr3_release(void);
static inline void vk_fsr3_eye(int eye) { (void)eye; }  // (stereo 3D: one history for both eyes)
bool vk_fsr3_dispatch(VkCommandBuffer cb, const Fsr3Frame *frame);
bool vk_fsr4_available(void);  // (never: a Windows DLL - runtime/ps5/odyssey_unavailable.c, for the menu's C++ too)
static inline bool vk_fg_active(void) { return false; }  // (no swapchain of AMD's: device.c fg_make)
static inline void vk_fg_wait(void) {}
#else  // (AMD's runtimes are Windows DLLs: elsewhere FSR 3.1 / 4 and frame generation are never available)
#ifdef __linux__  // (but for a FSR 4 library of the player's own: ODYSSEY_FSR4_LIB, fsr3_sdk.c)
void vk_fsr3_init(void);
bool vk_fsr3_available(void);
bool vk_fsr4_available(void);
void vk_fsr3_release(void);
void vk_fsr3_eye(int eye);
bool vk_fsr3_dispatch(VkCommandBuffer cb, const Fsr3Frame *frame);
#else
static inline bool vk_fsr3_available(void) { return false; }
static inline bool vk_fsr4_available(void) { return false; }
static inline void vk_fsr3_release(void) {}
static inline void vk_fsr3_eye(int eye) { (void)eye; }
static inline bool vk_fsr3_dispatch(VkCommandBuffer cb, const Fsr3Frame *f) { (void)cb, (void)f; return false; }
#endif
static inline bool vk_fg_wanted(void) { return false; }
static inline bool vk_fg_active(void) { return false; }
static inline void vk_fg_prepare(VkCommandBuffer cb, const FgFrame *f) { (void)cb, (void)f; }
static inline void vk_fg_wait(void) {}
#endif
