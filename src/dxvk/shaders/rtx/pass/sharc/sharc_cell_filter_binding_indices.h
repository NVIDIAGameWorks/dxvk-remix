/*
* Copyright (c) 2026, NVIDIA CORPORATION. All rights reserved.
*
* Permission is hereby granted, free of charge, to any person obtaining a
* copy of this software and associated documentation files (the "Software"),
* to deal in the Software without restriction, including without limitation
* the rights to use, copy, modify, merge, publish, distribute, sublicense,
* and/or sell copies of the Software, and to permit persons to whom the
* Software is furnished to do so, subject to the following conditions:
*
* The above copyright notice and this permission notice shall be included in
* all copies or substantial portions of the Software.
*
* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
* IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
* THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
* LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
* FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
* DEALINGS IN THE SOFTWARE.
*/
#pragma once

#define SHARC_CELL_FILTER_BINDING_CONSTANTS_INPUT 0
#define SHARC_CELL_FILTER_BINDING_HASH_ENTRIES_INPUT_OUTPUT 10
#define SHARC_CELL_FILTER_BINDING_RESOLVED_INPUT_OUTPUT 11
#define SHARC_CELL_FILTER_BINDING_OBSERVATIONS_INPUT_OUTPUT 12
#define SHARC_CELL_FILTER_BINDING_GUIDANCE_INPUT_OUTPUT 13
#define SHARC_CELL_FILTER_BINDING_HISTORY_INPUT 14
#define SHARC_CELL_FILTER_BINDING_FILTERED_OUTPUT 15
#define SHARC_CELL_FILTER_BINDING_ACCUMULATION_INPUT_OUTPUT 16
#define SHARC_CELL_FILTER_BINDING_NEIGHBOR_MASK_INPUT_OUTPUT 17
#define SHARC_CELL_FILTER_BINDING_STATE_INPUT_OUTPUT 18
#define SHARC_CELL_FILTER_BLOCK_SIZE 256
#define SHARC_CELL_FILTER_SCAN_BLOCK_SIZE 64
#define SHARC_CELL_FILTER_THREADS_PER_CELL 8
#define SHARC_CELL_FILTER_CELLS_PER_BATCH (SHARC_CELL_FILTER_SCAN_BLOCK_SIZE / SHARC_CELL_FILTER_THREADS_PER_CELL)
// Filter threads scan one uint4 of state bytes each.
#define SHARC_CELL_FILTER_SLOTS_PER_SCAN_THREAD 16
#define SHARC_CELL_FILTER_SLOTS_PER_SCAN_GROUP (SHARC_CELL_FILTER_SCAN_BLOCK_SIZE * SHARC_CELL_FILTER_SLOTS_PER_SCAN_THREAD)

// Byte per slot written by sharc_cell_resolve; this bit marks the cells sharc_cell_filter must filter.
#define SHARC_CELL_STATE_QUEUED 0x80u

// Hashed byte mask of cells that can contribute as filter neighbors. Entries hold a nonzero per-frame tag,
// so an entry without the current tag rules a neighbor out and the mask never needs clearing.
#define SHARC_CELL_FILTER_NEIGHBOR_MASK_SIZE (1u << 21)
