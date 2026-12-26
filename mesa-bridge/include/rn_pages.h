// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

/* macOS has no dma-buf. To the bridge a "dma-buf" is a file that names a range of this process's own memory: it holds one struct rn_pages_file, and importing its descriptor as a
 * dma-buf is a host-pointer import of that range (the kext wires the pages; nothing is copied). The range is page-aligned and stays the caller's. A program that wants an image
 * to lie in place in memory it already has (an IOSurface's pages, a display surface) takes this road: metal2vulkan-runtime keeps a texture in place over a dma-buf's import on a
 * discrete GPU, and copies over a host pointer's import there. */
#ifndef RN_PAGES_H
#define RN_PAGES_H
#include <stdint.h>

#define RN_PAGES_MAGIC 0x31736567615052ull      /* "RPages1" */
struct rn_pages_file {
   uint64_t magic, addr, size;
};

#endif
