/*
 * Vortex public API. Without LD_PRELOAD the wrappers are no-ops and vx_is_active() returns 0.
 */

#ifndef VORTEX_H
#define VORTEX_H

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#define VX_WEAK __attribute__((weak))
#else
#define VX_WEAK
#endif

/* weak: links without -lvortex */
VX_WEAK int vortex_is_active(void);
VX_WEAK void vortex_pause(void);
VX_WEAK void vortex_resume(void);
VX_WEAK void vortex_checkpoint(const char *name);
VX_WEAK void vortex_dump_report(const char *path);

static inline int vx_is_active(void)
{
    return vortex_is_active ? vortex_is_active() : 0;
}

static inline void vx_pause(void)
{
    if (vortex_pause)
        vortex_pause();
}

static inline void vx_resume(void)
{
    if (vortex_resume)
        vortex_resume();
}

static inline void vx_checkpoint(const char *name)
{
    if (vortex_checkpoint)
        vortex_checkpoint(name);
}

static inline void vx_dump_report(const char *path)
{
    if (vortex_dump_report)
        vortex_dump_report(path);
}

#ifdef __cplusplus
}
#endif

#endif /* VORTEX_H */
