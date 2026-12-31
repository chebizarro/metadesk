#ifndef MD_MCP_COMPUTER_OBSERVE_H
#define MD_MCP_COMPUTER_OBSERVE_H

#include "a11y_snapshot.h"
#include "input.h"
#include "mcp_context.h"

#define MD_COMPUTER_MARK_LIMIT 50

typedef struct {
    char node_id[512]; /* native stable ID; never sent as a mark ID */
    int x, y, w, h;   /* original global bounds, not quantized screenshot pixels */
    enum MdA11yRole role;
} MdComputerTarget;

typedef struct {
    size_t count;
    MdComputerTarget targets[MD_COMPUTER_MARK_LIMIT];
} MdComputerMarks;

/* Append marks and a11y status for a scaled, full-frame observation. */
bool md_mcp_computer_observe(MdA11ySnapshot *snapshot, const MdInputBounds *frame,
    uint32_t width, uint32_t height, cJSON *meta, MdComputerMarks *marks);
const MdComputerTarget *md_mcp_computer_mark(const MdComputerMarks *marks, const char *id);
MdMcpCode md_mcp_computer_target_check(MdA11ySnapshot *snapshot, const MdComputerTarget *target);
/* Centre of the visible part of the target, in global desktop coordinates. */
bool md_mcp_computer_target_center(const MdComputerTarget *target, const MdInputBounds *frame,
    int *x, int *y);
/* Convert a global point to a frame pixel and verify its actual native hit. */
bool md_mcp_computer_target_point(MdA11yCtx *a11y, const MdComputerTarget *target,
    const MdInputBounds *frame, int gx, int gy, int *fx, int *fy);

#endif
