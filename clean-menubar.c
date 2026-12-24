#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <CoreGraphics/CoreGraphics.h>

typedef int CGSConnection;
extern CGSConnection CGSMainConnectionID(void);
typedef int (*SLSBoolFn)(int, int);
typedef int (*SLSGetBoolFn)(int, int*);

#define PACIBSP   0xd503237f
#define ARM64_RET 0xD65F03C0

static pid_t find_pid(const char *name) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "pgrep -x %s", name);
    pid_t pid = 0;
    FILE *p = popen(cmd, "r");
    if (p) { fscanf(p, "%d", &pid); pclose(p); }
    return pid;
}

static int read4(mach_port_t task, mach_vm_address_t addr, uint32_t *out) {
    vm_offset_t data; mach_msg_type_number_t sz;
    kern_return_t kr = mach_vm_read(task, addr, 4, &data, &sz);
    if (kr) return kr;
    *out = *(uint32_t *)data;
    mach_vm_deallocate(mach_task_self(), data, sz);
    return 0;
}

// 0 = written and re-protected, 1 = write failed (nothing changed),
// 2 = written but re-protect failed (page left writable and non-executable).
static int write4(mach_port_t task, mach_vm_address_t addr, uint32_t val) {
    mach_vm_address_t page = addr & ~0x3FFFULL;
    kern_return_t kr = mach_vm_protect(task, page, 0x4000, FALSE,
        VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (kr) return 1;
    kr = mach_vm_write(task, addr, (vm_offset_t)&val, 4);
    if (kr) return 1;
    for (int i = 0; i < 3; i++) {
        if (mach_vm_protect(task, page, 0x4000, FALSE,
                VM_PROT_READ | VM_PROT_EXECUTE) == KERN_SUCCESS)
            return 0;
        usleep(1000);
    }
    return 2;
}

static int apply(mach_port_t task, mach_vm_address_t addr,
                 uint32_t original, uint32_t replacement, int revert,
                 const char *name) {
    uint32_t current;
    if (read4(task, addr, &current)) { fprintf(stderr, "  %s: read failed.\n", name); return 1; }

    uint32_t expect = revert ? replacement : original;
    uint32_t target = revert ? original : replacement;

    if (current == target) {
        printf("  %s: already %s.\n", name, revert ? "visible" : "hidden");
        return 0;
    }
    if (current != expect) {
        fprintf(stderr, "  %s: unexpected value 0x%08x, skipping.\n", name, current);
        return 1;
    }

    int wr = write4(task, addr, target);
    if (wr == 1) { fprintf(stderr, "  %s: write failed.\n", name); return 1; }

    uint32_t verify;
    read4(task, addr, &verify);
    if (verify != target) { fprintf(stderr, "  %s: verification failed.\n", name); return 1; }

    if (wr == 2) {
        fprintf(stderr, "  %s: patched, but re-protect failed; page left writable and non-executable.\n", name);
        return 1;
    }

    printf("  %s: %s.\n", name, revert ? "restored" : "hidden");
    return 0;
}

static int status(mach_port_t task, mach_vm_address_t addr,
                  uint32_t original, uint32_t replacement, const char *name) {
    uint32_t current;
    if (read4(task, addr, &current)) return 1;
    if (current == replacement)
        printf("  %s: HIDDEN\n", name);
    else if (current == original)
        printf("  %s: visible (original)\n", name);
    else
        printf("  %s: unknown (0x%08x)\n", name, current);
    return 0;
}

static mach_port_t task_for(const char *name) {
    pid_t pid = find_pid(name);
    if (!pid) { fprintf(stderr, "%s not running.\n", name); return 0; }
    mach_port_t task;
    kern_return_t kr = task_for_pid(mach_task_self(), pid, &task);
    if (kr) { fprintf(stderr, "task_for_pid(%s) failed (kr=%d). Need SIP off + root.\n", name, kr); return 0; }
    return task;
}

static int vmmap_text(pid_t pid, const char *grep_pat, uint64_t *start, uint64_t *end) {
    char cmd[256];
    snprintf(cmd, sizeof(cmd),
        "vmmap %d 2>/dev/null | grep '__TEXT' | grep '%s'", pid, grep_pat);
    FILE *f = popen(cmd, "r");
    if (!f) return 0;

    *start = UINT64_MAX;
    *end = 0;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        for (int i = 0; i < (int)strlen(line) - 2; i++) {
            if ((line[i] >= '0' && line[i] <= '9') || (line[i] >= 'a' && line[i] <= 'f')) {
                p = &line[i]; break;
            }
        }
        char *dash;
        uint64_t s = strtoull(p, &dash, 16);
        uint64_t e = (dash && *dash == '-') ? strtoull(dash + 1, NULL, 16) : s;
        if (s && s < *start) *start = s;
        if (e > *end) *end = e;
    }
    pclose(f);
    return *start != UINT64_MAX && *end > *start;
}

#define GLOW_ORIGINAL 0x9a9f1129
#define GLOW_PATCHED  0xD2800009

static mach_vm_address_t glow_addr(void) {
    void *qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_LAZY);
    void *fn = qc ? dlsym(qc, "CARenderUpdateSetSecureIndicatorsEnabled") : NULL;
    if (!fn) { fprintf(stderr, "CARenderUpdateSetSecureIndicatorsEnabled not found.\n"); return 0; }

    uint32_t *insns = (uint32_t *)fn;
    for (int i = 0; i < 8; i++) {
        if (insns[i] == GLOW_ORIGINAL || insns[i] == GLOW_PATCHED) {
            printf("  Found glow target at fn+0x%x\n", i * 4);
            return (mach_vm_address_t)fn + i * 4;
        }
    }

    fprintf(stderr, "Glow target not found.\n");
    return 0;
}

#define DOT_PROLOGUE_LEN 5
static const uint32_t dot_prologue[DOT_PROLOGUE_LEN] = {
    PACIBSP,
    0xd10103ff,
    0xa90157f6,
    0xa9024ff4,
    0xa9037bfd,
};

#define DOT_ORIGINAL PACIBSP
#define DOT_PATCHED  ARM64_RET

static mach_vm_address_t dot_addr(mach_port_t task) {
    void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
    if (!sl) { fprintf(stderr, "Cannot load SkyLight.\n"); return 0; }

    Dl_info info;
    void *known = dlsym(sl, "SLSMainConnectionID");
    if (!known || !dladdr(known, &info)) {
        fprintf(stderr, "Cannot find SkyLight base.\n");
        return 0;
    }
    uint64_t sl_base = (uint64_t)info.dli_fbase;

    uint64_t search_start = sl_base + 0x20000;
    uint64_t search_end;

    // Scan up to the real end of SkyLight's __TEXT, so a function that moved
    // past the old fixed window is still found. Fall back to a wide window.
    uint64_t t_start, t_end;
    pid_t ws_pid = find_pid("WindowServer");
    if (ws_pid && vmmap_text(ws_pid, "SkyLight", &t_start, &t_end) && t_end > search_start)
        search_end = t_end;
    else
        search_end = search_start + 0x200000;

    const uint64_t CHUNK = 0x100000, OVERLAP = 0x1000;
    mach_vm_address_t best = 0;

    for (uint64_t pos = search_start; pos < search_end && !best; pos += CHUNK - OVERLAP) {
        uint64_t len = search_end - pos;
        if (len > CHUNK) len = CHUNK;

        vm_offset_t data; mach_msg_type_number_t cnt;
        if (mach_vm_read(task, pos, len, &data, &cnt) != KERN_SUCCESS) continue;

        uint32_t *insns = (uint32_t *)data;
        int n = cnt / 4;
        for (int i = 0; i < n - 10; i++) {
            uint32_t first = insns[i];
            if (first != DOT_ORIGINAL && first != DOT_PATCHED) continue;
            int match = 1;
            for (int j = 1; j < DOT_PROLOGUE_LEN; j++) {
                if (insns[i + j] != dot_prologue[j]) { match = 0; break; }
            }
            if (!match) continue;

            uint32_t i24 = insns[i + 6];
            uint32_t i28 = insns[i + 7];
            if (((i24 & 0x9F000000) == 0x90000000) && ((i28 & 0xFFC00000) == 0xF9400000)) {
                best = pos + (uint64_t)i * 4;
                break;
            }
        }
        mach_vm_deallocate(mach_task_self(), data, cnt);
    }

    if (!best) {
        fprintf(stderr, "Dot target not found in SkyLight.\n");
        return 0;
    }

    printf("  Found dot target at 0x%llx (SkyLight+0x%llx)\n", best, best - sl_base);
    return best;
}

static void *skylight(void) {
    static void *sl = NULL;
    if (!sl) sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
    return sl;
}

static int dot_ext_set(int suppress) {
    void *sl = skylight();
    if (!sl) { fprintf(stderr, "Cannot load SkyLight.\n"); return 1; }

    SLSBoolFn allowFn = dlsym(sl, "SLSAllowPrivacyIndicatorSuppression");
    SLSBoolFn setExtFn = dlsym(sl, "SLSSetSuppressPrivacyIndicatorOnExternalDisplays");

    if (!allowFn || !setExtFn) {
        fprintf(stderr, "SLS suppression functions not found.\n");
        return 1;
    }

    CGSConnection cid = CGSMainConnectionID();
    int err1 = allowFn(cid, suppress ? 1 : 0);
    int err2 = setExtFn(cid, suppress ? 1 : 0);

    if (err1 || err2) {
        fprintf(stderr, "  Dot (external): failed (allow=%d, ext=%d).\n", err1, err2);
        return 1;
    }

    printf("  Dot (external): %s.\n", suppress ? "hidden" : "restored");
    return 0;
}

static int dot_ext_status(void) {
    void *sl = skylight();
    if (!sl) return 1;

    SLSGetBoolFn getFn = dlsym(sl, "SLSGetSuppressPrivacyIndicatorOnExternalDisplays");
    if (!getFn) return 1;

    CGSConnection cid = CGSMainConnectionID();
    int val = 0;
    int err = getFn(cid, &val);
    if (err) {
        printf("  Dot (external): cannot read status (err=%d)\n", err);
        return 1;
    }
    printf("  Dot (external): %s\n", val ? "HIDDEN" : "visible (original)");
    return 0;
}

static int ax_set(int suppress) {
    system("mkdir -p /Library/Preferences/FeatureFlags/Domain 2>/dev/null");
    if (suppress) {
        system("defaults write /Library/Preferences/FeatureFlags/Domain/TCC "
               "AX_TRANSPARENCY_INDICATOR -dict Enabled -bool false");
    } else {
        system("defaults delete /Library/Preferences/FeatureFlags/Domain/TCC "
               "AX_TRANSPARENCY_INDICATOR 2>/dev/null");
    }

    char user[128] = {0};
    FILE *uf = popen("stat -f %Su /dev/console", "r");
    if (uf) { if (fscanf(uf, "%127s", user) != 1) user[0] = '\0'; pclose(uf); }

    if (user[0] && strcmp(user, "root") != 0) {
        char cmd[512];
        snprintf(cmd, sizeof(cmd),
            "su \"%s\" -c '"
            "defaults -currentHost write com.apple.accessibility.AXVisualSupportAgent "
            "\"NSStatusItem VisibleCC Item-0\" -bool %s"
            "'", user, suppress ? "false" : "true");
        system(cmd);
    } else {
        printf("  AX indicator (per-user item): no logged-in user, skipped.\n");
    }

    system("killall AXVisualSupportAgent 2>/dev/null");

    printf("  AX indicator: %s.\n", suppress ? "hidden" : "restored");
    return 0;
}

static int ax_status(void) {
    FILE *f = popen("defaults read /Library/Preferences/FeatureFlags/Domain/TCC "
                     "AX_TRANSPARENCY_INDICATOR 2>/dev/null | grep -c 'Enabled = 0'", "r");
    int flag_hidden = 0;
    if (f) { if (fscanf(f, "%d", &flag_hidden) != 1) flag_hidden = 0; pclose(f); }

    char user[128] = {0};
    FILE *uf = popen("stat -f %Su /dev/console", "r");
    if (uf) { if (fscanf(uf, "%127s", user) != 1) user[0] = '\0'; pclose(uf); }

    int item_hidden = -1;   // -1 = unknown (no logged-in user)
    if (user[0] && strcmp(user, "root") != 0) {
        char cmd[512];
        snprintf(cmd, sizeof(cmd),
            "su \"%s\" -c 'defaults -currentHost read "
            "com.apple.accessibility.AXVisualSupportAgent "
            "\"NSStatusItem VisibleCC Item-0\" 2>/dev/null'", user);
        FILE *cf = popen(cmd, "r");
        if (cf) {
            char out[64] = {0};
            if (fscanf(cf, "%63s", out) == 1) item_hidden = (strcmp(out, "0") == 0);
            pclose(cf);
        }
    }

    printf("  AX indicator: feature flag %s, per-user item %s\n",
           flag_hidden ? "HIDDEN" : "visible",
           item_hidden < 0 ? "unknown" : (item_hidden ? "HIDDEN" : "visible"));
    return 0;
}

#define PILL_ORIGINAL PACIBSP
#define PILL_PATCHED  ARM64_RET

static int64_t adrp_imm(uint32_t insn) {
    uint32_t immlo = (insn >> 29) & 0x3;
    uint32_t immhi = (insn >> 5) & 0x7FFFF;
    int64_t imm = (int64_t)((immhi << 2) | immlo);
    if (imm & (1ULL << 20)) imm |= ~((1ULL << 21) - 1);
    return imm << 12;
}

static mach_vm_address_t pill_addr(mach_port_t task) {
    pid_t pid = find_pid("ControlCenter");
    if (!pid) return 0;

    uint64_t text_start, text_end;
    if (!vmmap_text(pid, "ControlCenter$", &text_start, &text_end)) {
        fprintf(stderr, "Cannot find ControlCenter text.\n");
        return 0;
    }
    uint64_t text_size = text_end - text_start;

    static const char needle[] = "Active activity attributions changed";
    uint64_t str_addr = 0;

    // Chunks overlap so a match on a chunk boundary is never split.
    const uint64_t CHUNK = 0x100000, OVERLAP = 0x1000;

    for (uint64_t off = 0; off < text_size && !str_addr; off += CHUNK - OVERLAP) {
        uint64_t chunk = text_size - off;
        if (chunk > CHUNK) chunk = CHUNK;

        vm_offset_t data; mach_msg_type_number_t cnt;
        if (mach_vm_read(task, text_start + off, chunk, &data, &cnt)) continue;

        for (uint64_t i = 0; i + sizeof(needle) - 1 <= cnt; i++) {
            if (memcmp((char *)data + i, needle, sizeof(needle) - 1) == 0) {
                str_addr = text_start + off + i;
                break;
            }
        }
        mach_vm_deallocate(mach_task_self(), data, cnt);
    }

    if (!str_addr) {
        fprintf(stderr, "Pill target string not found.\n");
        return 0;
    }

    uint64_t str_page = str_addr & ~0xFFFULL;
    uint32_t str_pageoff = str_addr & 0xFFF;

    mach_vm_address_t found = 0;
    for (uint64_t off = 0; off < text_size && !found; off += CHUNK - OVERLAP) {
        uint64_t chunk = text_size - off;
        if (chunk > CHUNK) chunk = CHUNK;

        vm_offset_t data; mach_msg_type_number_t cnt;
        if (mach_vm_read(task, text_start + off, chunk, &data, &cnt)) continue;

        uint32_t *insns = (uint32_t *)data;
        int n = cnt / 4;

        for (int i = 0; i < n - 1; i++) {
            uint32_t adrp = insns[i];
            if ((adrp & 0x9F000000) != 0x90000000) continue;

            uint64_t pc = text_start + off + (uint64_t)i * 4;
            uint64_t page = (pc & ~0xFFFULL) + adrp_imm(adrp);
            if (page != str_page) continue;

            uint32_t add = insns[i + 1];
            if ((add & 0xFFC00000) != 0x91000000) continue;
            if (((add >> 5) & 0x1F) != (adrp & 0x1F)) continue;   // ADD Rn must equal ADRP Rd
            uint32_t add_imm = (add >> 10) & 0xFFF;
            if (add_imm != str_pageoff) continue;

            uint64_t off_i = off + (uint64_t)i * 4;
            uint64_t search_back = (off_i >= 0x2000) ? 0x2000 : off_i;
            vm_offset_t bdata; mach_msg_type_number_t bcnt;
            if (mach_vm_read(task, pc - search_back, search_back, &bdata, &bcnt) == 0) {
                uint32_t *bi = (uint32_t *)bdata;
                for (int j = bcnt / 4 - 1; j >= 0; j--) {
                    if (bi[j] == PACIBSP || bi[j] == ARM64_RET) {
                        found = (pc - search_back) + j * 4;
                        break;
                    }
                }
                mach_vm_deallocate(mach_task_self(), bdata, bcnt);
            }
            break;
        }
        mach_vm_deallocate(mach_task_self(), data, cnt);
    }

    if (!found) {
        fprintf(stderr, "Pill target not found.\n");
        return 0;
    }

    printf("  Found pill target at 0x%llx (ControlCenter+0x%llx)\n",
           found, found - text_start);
    return found;
}

int main(int argc, char **argv) {
    int revert = 0, status_only = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--revert") == 0) revert = 1;
        else if (strcmp(argv[i], "--status") == 0) status_only = 1;
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: sudo %s [--revert | --status]\n\n"
                   "  (default)   Clean the menu bar\n"
                   "  --revert    Restore all\n"
                   "  --status    Show current state\n", argv[0]);
            return 0;
        }
    }

    if (getuid() != 0) {
        fprintf(stderr, "Must run as root (sudo).\n");
        return 1;
    }

    // WindowServer may not be up yet on an early-boot run. Do whatever each
    // step allows instead of aborting the whole run; the AX feature flag, for
    // one, needs no WindowServer.
    mach_port_t ws = task_for("WindowServer");
    mach_vm_address_t ga = ws ? glow_addr() : 0;
    mach_vm_address_t da = ws ? dot_addr(ws) : 0;

    mach_port_t cc = task_for("ControlCenter");
    mach_vm_address_t pa = cc ? pill_addr(cc) : 0;

    if (status_only) {
        if (ga) status(ws, ga, GLOW_ORIGINAL, GLOW_PATCHED, "Glow");
        if (da) status(ws, da, DOT_ORIGINAL, DOT_PATCHED, "Dot");
        dot_ext_status();
        if (pa) status(cc, pa, PILL_ORIGINAL, PILL_PATCHED, "Pill");
        ax_status();
        return 0;
    }

    printf("%s:\n", revert ? "Restoring" : "Hiding");
    if (ga) apply(ws, ga, GLOW_ORIGINAL, GLOW_PATCHED, revert, "Glow");
    if (da) apply(ws, da, DOT_ORIGINAL, DOT_PATCHED, revert, "Dot");
    dot_ext_set(revert ? 0 : 1);
    if (pa) apply(cc, pa, PILL_ORIGINAL, PILL_PATCHED, revert, "Pill");
    ax_set(revert ? 0 : 1);
    return 0;
}
