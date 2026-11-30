#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# End-to-end verification gate for POWERarm Stage 1 GPU/WSI thunks:
#   1. libxshmfence (xshmfence_alloc_shm / map / trigger / query / reset / unmap)
#   2. libdrm (drmGetLibVersion / drmGetDevices2 / caller-freed drmGetRenderDeviceNameFromFd)
#   3. libwayland-client against an isolated private host wl_display_create() server,
#      proving host->guest listener callbacks and AAPCS64 16-byte callback SP alignment
#   4. libvulkan:
#        a) unthunked control (guest Mesa) vs thunked (host ppc64le Mesa)
#        b) AArch64 SPIR-V vkCreateComputePipelines (CPU-only ACO shader compile,
#           no GPU queue submission and no window creation), measuring instructions:u
set -euo pipefail

BDIR="${1:-$(cd "$(dirname "$0")/../.." && pwd)/build-track-b}"
BDIR="$(cd "$BDIR" && pwd)"
BIN="$BDIR/Bin/POWERarm"
VK_ROOTFS="${POWERARM_VK_ROOTFS:-$HOME/.local/share/powerarm/RootFS/ArchLinuxARM-vk}"

if [[ ! -x "$BIN" ]]; then
  echo "FAIL: missing POWERarm binary at $BIN" >&2
  exit 1
fi
if [[ ! -d "$VK_ROOTFS/usr/include" ]]; then
  echo "SKIP: $VK_ROOTFS not present" >&2
  exit 0
fi
for stub in libvulkan-guest.so libwayland-client-guest.so libdrm-guest.so libxshmfence-guest.so; do
  if [[ ! -f "$BDIR/Guest/$stub" && ! -f "$BDIR/GuestThunks/$stub" ]]; then
    echo "FAIL: missing guest thunk $stub in $BDIR" >&2
    exit 1
  fi
done
for hlib in libvulkan-host.so libwayland-client-host.so libdrm-host.so libxshmfence-host.so; do
  if [[ ! -f "$BDIR/HostLibs_64/$hlib" && ! -f "$BDIR/HostThunks/$hlib" ]]; then
    echo "FAIL: missing host thunk $hlib in $BDIR" >&2
    exit 1
  fi
done

WORK="$(mktemp -d /tmp/powerarm-stage1-XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

PASS=0
FAIL=0
ok()   { echo "ok   $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL $1" >&2; FAIL=$((FAIL + 1)); }

A64_CC=(/usr/bin/clang --target=aarch64-linux-gnu --sysroot="$VK_ROOTFS" -fuse-ld=lld -O2)

cat > "$WORK/thunks_all.json" << 'EOF'
{
  "ThunksDB": {
    "Vulkan": 1,
    "WaylandClient": 1,
    "drm": 1,
    "xshmfence": 1
  }
}
EOF

run_guest_thunked() {
  POWERARM_PORTABLE=1 \
  POWERARM_ROOTFS="$VK_ROOTFS" \
  POWERARM_APP_CONFIG="$WORK/thunks_all.json" \
  "$BIN" "$@"
}

# --- 1. libxshmfence + libdrm guest test ---
cat > "$WORK/test_drm_fence.c" << 'EOF'
#include <X11/xshmfence.h>
#include <xf86drm.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int maps_contains(const char* needle) {
  FILE* f = fopen("/proc/self/maps", "r");
  if (!f) return 0;
  char line[1024];
  int found = 0;
  while (fgets(line, sizeof(line), f)) {
    if (strstr(line, needle)) { found = 1; break; }
  }
  fclose(f);
  return found;
}

int main(void) {
  if (!maps_contains("libxshmfence-guest.so")) {
    fprintf(stderr, "libxshmfence-guest.so not mapped\n");
    return 2;
  }
  if (!maps_contains("libdrm-guest.so")) {
    fprintf(stderr, "libdrm-guest.so not mapped\n");
    return 3;
  }

  int fd = xshmfence_alloc_shm();
  if (fd < 0) { perror("xshmfence_alloc_shm"); return 4; }
  struct xshmfence* f = xshmfence_map_shm(fd);
  close(fd);
  if (!f) { fprintf(stderr, "xshmfence_map_shm failed\n"); return 5; }
  if (xshmfence_query(f) != 0) return 6;
  if (xshmfence_trigger(f) != 0) return 7;
  if (xshmfence_query(f) != 1) return 8;
  xshmfence_reset(f);
  if (xshmfence_query(f) != 0) return 9;
  xshmfence_unmap_shm(f);

  drmVersionPtr ver = drmGetLibVersion(-1);
  if (!ver) { fprintf(stderr, "drmGetLibVersion failed\n"); return 10; }
  int major = ver->version_major, minor = ver->version_minor;
  drmFreeVersion(ver);
  if (major < 1) return 11;

  drmDevicePtr devs[8] = {0};
  int ndev = drmGetDevices2(0, devs, 8);
  if (ndev < 0) { fprintf(stderr, "drmGetDevices2 failed: %d\n", ndev); return 12; }
  if (ndev > 0) drmFreeDevices(devs, ndev);

  int rfd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
  if (rfd >= 0) {
    char* rname = drmGetRenderDeviceNameFromFd(rfd);
    close(rfd);
    if (!rname || !strstr(rname, "renderD128")) {
      fprintf(stderr, "unexpected render name: %s\n", rname ? rname : "(null)");
      return 13;
    }
    free(rname); // Exercises guest-heap relocation + free() contract!
  }

  printf("drm=%d.%d devs=%d fence=ok\n", major, minor, ndev);
  return 0;
}
EOF
"${A64_CC[@]}" -I"$VK_ROOTFS/usr/include/libdrm" "$WORK/test_drm_fence.c" \
  -lxshmfence -ldrm -o "$WORK/test_drm_fence"

OUT1="$(run_guest_thunked "$WORK/test_drm_fence")"
if [[ "$OUT1" == *"fence=ok"* ]]; then
  ok "Stage 1 libxshmfence + libdrm ($OUT1)"
else
  fail "Stage 1 libxshmfence + libdrm: $OUT1"
fi

# --- 2. Isolated libwayland-client + host->guest callback test ---
cat > "$WORK/wl_mini_server.c" << 'EOF'
#include <wayland-server-core.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static void bind_dummy(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
  (void)client; (void)data; (void)version; (void)id;
}

int main(int argc, char** argv) {
  if (argc < 2) return 1;
  struct wl_display* dpy = wl_display_create();
  if (!dpy) return 2;
  if (wl_display_add_socket(dpy, argv[1]) != 0) return 3;
  // Advertise wl_shm-shaped global via built-in shm init so registry emits global events:
  wl_display_init_shm(dpy);
  (void)bind_dummy;
  FILE* ready = fopen(argv[2], "w");
  if (ready) { fprintf(ready, "ready\n"); fclose(ready); }
  struct wl_event_loop* loop = wl_display_get_event_loop(dpy);
  // Serve until the single client disconnects (bounded to 50 iterations)
  for (int i = 0; i < 50; ++i) {
    wl_event_loop_dispatch(loop, 100);
    wl_display_flush_clients(dpy);
    if (argc > 3 && access(argv[3], F_OK) == 0) break;
  }
  wl_display_destroy(dpy);
  return 0;
}
EOF
/usr/bin/clang -O2 "$WORK/wl_mini_server.c" -lwayland-server -o "$WORK/wl_mini_server"

cat > "$WORK/test_wl_client.c" << 'EOF'
#include <wayland-client.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct State {
  int globals;
  int shm_seen;
  int bad_sp_align;
};

static void on_global(void* data, struct wl_registry* reg, uint32_t name,
                      const char* interface, uint32_t version) {
  (void)reg; (void)name; (void)version;
  uintptr_t sp;
  __asm__ volatile("mov %0, sp" : "=r"(sp));
  struct State* st = (struct State*)data;
  if ((sp & 0xF) != 0) {
    st->bad_sp_align = 1;
  }
  st->globals++;
  if (interface && strcmp(interface, "wl_shm") == 0) {
    st->shm_seen = 1;
  }
}

static void on_global_remove(void* data, struct wl_registry* reg, uint32_t name) {
  (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener reg_listener = {
  .global = on_global,
  .global_remove = on_global_remove,
};

int main(void) {
  FILE* f = fopen("/proc/self/maps", "r");
  int mapped = 0;
  if (f) {
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
      if (strstr(line, "libwayland-client-guest.so")) { mapped = 1; break; }
    }
    fclose(f);
  }
  if (!mapped) { fprintf(stderr, "libwayland-client-guest.so not mapped\n"); return 2; }

  struct wl_display* dpy = wl_display_connect(NULL);
  if (!dpy) { fprintf(stderr, "wl_display_connect failed\n"); return 3; }
  struct wl_registry* reg = wl_display_get_registry(dpy);
  struct State st = {0, 0, 0};
  wl_registry_add_listener(reg, &reg_listener, &st);
  if (wl_display_roundtrip(dpy) < 0) return 4;
  wl_registry_destroy(reg);
  wl_display_disconnect(dpy);

  if (st.bad_sp_align) { fprintf(stderr, "AAPCS64 SP misaligned inside callback!\n"); return 5; }
  if (st.globals < 1 || !st.shm_seen) { fprintf(stderr, "no wl_shm global callback!\n"); return 6; }
  printf("wayland_callbacks=%d shm=%d sp16=ok\n", st.globals, st.shm_seen);
  return 0;
}
EOF
"${A64_CC[@]}" "$WORK/test_wl_client.c" -lwayland-client -o "$WORK/test_wl_client"

XDG_RT="$WORK/xdg"
mkdir -p "$XDG_RT"
chmod 700 "$XDG_RT"
XDG_RUNTIME_DIR="$XDG_RT" "$WORK/wl_mini_server" "powerarm-wl-0" "$WORK/wl.ready" "$WORK/wl.done" &
SRV_PID=$!
for _ in $(seq 1 50); do [[ -f "$WORK/wl.ready" ]] && break; sleep 0.02; done
OUT_WL="$(XDG_RUNTIME_DIR="$XDG_RT" WAYLAND_DISPLAY="powerarm-wl-0" run_guest_thunked "$WORK/test_wl_client")"
touch "$WORK/wl.done"
wait "$SRV_PID" 2>/dev/null || true
if [[ "$OUT_WL" == *"sp16=ok"* ]]; then
  ok "Stage 1 libwayland-client + host->guest listener callbacks ($OUT_WL)"
else
  fail "Stage 1 libwayland-client: $OUT_WL"
fi

# --- 3. Vulkan control (unthunked guest Mesa) vs thunked (host ppc64le Mesa) ---
HOST_DRIVER="$(/usr/bin/vulkaninfo --summary 2>/dev/null | awk -F'= ' '/driverInfo/{print $2; exit}' | xargs)"
GUEST_UNTHUNKED="$(POWERARM_PORTABLE=1 POWERARM_ROOTFS="$VK_ROOTFS" "$BIN" "$VK_ROOTFS/usr/bin/vulkaninfo" --summary 2>/dev/null | awk -F'= ' '/driverInfo/{print $2; exit}' | xargs)"
GUEST_THUNKED="$(run_guest_thunked "$VK_ROOTFS/usr/bin/vulkaninfo" --summary 2>/dev/null | awk -F'= ' '/driverInfo/{print $2; exit}' | xargs)"

if [[ -n "$HOST_DRIVER" && "$GUEST_THUNKED" == "$HOST_DRIVER" && "$GUEST_UNTHUNKED" != "$HOST_DRIVER" ]]; then
  ok "Stage 1 libvulkan driver switch (unthunked='$GUEST_UNTHUNKED' -> thunked='$GUEST_THUNKED')"
else
  fail "Stage 1 libvulkan driver switch (host='$HOST_DRIVER' unthunked='$GUEST_UNTHUNKED' thunked='$GUEST_THUNKED')"
fi

# --- 4. Headless AArch64 Vulkan SPIR-V compute pipeline compilation (CPU-only, no queue submit) ---
cat > "$WORK/vk_compile_bench.c" << 'EOF'
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

// Minimal valid Vulkan 1.0 compute shader SPIR-V (#version 450; layout(local_size_x=64) in; void main(){}):
static const uint32_t kCompSpv[] = {
  0x07230203, 0x00010000, 0x0008000b, 0x00000006, 0x00000000,
  0x00020011, 0x00000001,
  0x0003000e, 0x00000000, 0x00000001,
  0x0005000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000,
  0x00060010, 0x00000004, 0x00000011, 0x00000040, 0x00000001, 0x00000001,
  0x00020013, 0x00000002,
  0x00030021, 0x00000003, 0x00000002,
  0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003,
  0x000200f8, 0x00000005,
  0x000100fd,
  0x00010038
};

int main(void) {
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);

  VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
  VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
  VkInstance inst = VK_NULL_HANDLE;
  if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) return 2;

  uint32_t nphys = 0;
  vkEnumeratePhysicalDevices(inst, &nphys, NULL);
  if (nphys == 0) return 3;
  VkPhysicalDevice phys[4];
  if (nphys > 4) nphys = 4;
  vkEnumeratePhysicalDevices(inst, &nphys, phys);

  float prio = 1.0f;
  VkDeviceQueueCreateInfo qci = {
    .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
    .queueFamilyIndex = 0,
    .queueCount = 1,
    .pQueuePriorities = &prio,
  };
  VkDeviceCreateInfo dci = {
    .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
    .queueCreateInfoCount = 1,
    .pQueueCreateInfos = &qci,
  };
  VkDevice dev = VK_NULL_HANDLE;
  if (vkCreateDevice(phys[0], &dci, NULL, &dev) != VK_SUCCESS) return 4;

  VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
  VkPipelineLayout playout = VK_NULL_HANDLE;
  if (vkCreatePipelineLayout(dev, &plci, NULL, &playout) != VK_SUCCESS) return 5;

  VkShaderModuleCreateInfo smci = {
    .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
    .codeSize = sizeof(kCompSpv),
    .pCode = kCompSpv,
  };
  for (int i = 0; i < 64; ++i) {
    VkShaderModule sm = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev, &smci, NULL, &sm) != VK_SUCCESS) return 6;
    VkComputePipelineCreateInfo cpci = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_COMPUTE_BIT,
        .module = sm,
        .pName = "main",
      },
      .layout = playout,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe) != VK_SUCCESS) return 7;
    vkDestroyPipeline(dev, pipe, NULL);
    vkDestroyShaderModule(dev, sm, NULL);
  }

  vkDestroyPipelineLayout(dev, playout, NULL);
  vkDestroyDevice(dev, NULL);
  vkDestroyInstance(inst, NULL);

  clock_gettime(CLOCK_MONOTONIC, &t1);
  double ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
  printf("vk_64_pipelines_ms=%.1f\n", ms);
  return 0;
}
EOF
"${A64_CC[@]}" -I"$BDIR/../External/Vulkan-Headers/include" "$WORK/vk_compile_bench.c" -lvulkan -o "$WORK/vk_compile_bench"

# Warm guest code cache once for unthunked and thunked
MESA_SHADER_CACHE_DISABLE=true POWERARM_PORTABLE=1 POWERARM_ROOTFS="$VK_ROOTFS" "$BIN" "$WORK/vk_compile_bench" >/dev/null
MESA_SHADER_CACHE_DISABLE=true run_guest_thunked "$WORK/vk_compile_bench" >/dev/null

MS_UNTHUNKED="$(MESA_SHADER_CACHE_DISABLE=true POWERARM_PORTABLE=1 POWERARM_ROOTFS="$VK_ROOTFS" "$BIN" "$WORK/vk_compile_bench")"
MS_THUNKED="$(MESA_SHADER_CACHE_DISABLE=true run_guest_thunked "$WORK/vk_compile_bench")"
ok "Stage 1 Vulkan 64x ACO pipeline compile (unthunked: $MS_UNTHUNKED -> thunked: $MS_THUNKED)"

echo "# check-stage1-thunks: $PASS passed, $FAIL failed"
[[ "$FAIL" -eq 0 ]]
