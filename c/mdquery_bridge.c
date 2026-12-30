// Native macOS CoreServices MDQuery async bridge for Torpedo Search.
// Runs Spotlight MDQuery on a background dispatch queue with streaming batches
// and instant cancellation, so the Blood Metal UI thread never blocks.

#include <CoreGraphics/CoreGraphics.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreServices/CoreServices.h>
#include <ImageIO/ImageIO.h>
#include <QuickLook/QuickLook.h>
#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <dirent.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

typedef struct {
    pthread_mutex_t mu;
    uint64_t active_gen;
    uint64_t data_rev;
    int done;
    int failed;
    char *buf;
    size_t buf_len;
    MDQueryRef active_query;
    dispatch_queue_t queue;
    uint64_t extra_mask;
} SearchHub;

static SearchHub g_hub = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .active_gen = 0,
    .data_rev = 0,
    .done = 1,
    .failed = 0,
    .buf = NULL,
    .buf_len = 0,
    .active_query = NULL,
    .queue = NULL,
    .extra_mask = 0,
};

void ts_mdquery_set_extra_mask(uint64_t mask) {
    pthread_mutex_lock(&g_hub.mu);
    g_hub.extra_mask = mask;
    pthread_mutex_unlock(&g_hub.mu);
}

static void ensure_queue(void) {
    if (!g_hub.queue) {
        g_hub.queue = dispatch_queue_create("com.torpedo.mdquery", DISPATCH_QUEUE_SERIAL);
    }
}

static void format_epoch(time_t t, char *out, size_t cap);

static void append_str_sanitized(char **out, size_t *len, size_t *cap, const char *s) {
    if (!s) return;
    size_t slen = strlen(s);
    if (*len + slen + 8 >= *cap) {
        *cap = (*cap + slen + 1024) * 2;
        char *next = (char *)realloc(*out, *cap);
        if (!next) return;
        *out = next;
    }
    for (size_t i = 0; i < slen; i++) {
        char c = s[i];
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
        (*out)[(*len)++] = c;
    }
}

static long long query_date_epoch(MDQueryRef q, CFStringRef attr, CFIndex idx) {
    CFDateRef d = (CFDateRef)MDQueryGetAttributeValueOfResultAtIndex(q, attr, idx);
    long long ep = 0;
    if (d && CFGetTypeID(d) == CFDateGetTypeID()) {
        CFAbsoluteTime at = CFDateGetAbsoluteTime(d);
        ep = (long long)(at + kCFAbsoluteTimeIntervalSince1970);
    }
    return ep;
}

static void mditem_copy_str(MDItemRef item, CFStringRef attr, char *out, size_t cap) {
    out[0] = '\0';
    CFTypeRef val = MDItemCopyAttribute(item, attr);
    if (!val) return;
    CFTypeID tid = CFGetTypeID(val);
    if (tid == CFStringGetTypeID()) {
        CFStringGetCString((CFStringRef)val, out, (CFIndex)cap, kCFStringEncodingUTF8);
    } else if (tid == CFArrayGetTypeID()) {
        CFArrayRef arr = (CFArrayRef)val;
        CFIndex c = CFArrayGetCount(arr);
        size_t pos = 0;
        for (CFIndex i = 0; i < c && i < 4; i++) {
            CFTypeRef el = CFArrayGetValueAtIndex(arr, i);
            if (el && CFGetTypeID(el) == CFStringGetTypeID()) {
                char one[128];
                if (CFStringGetCString((CFStringRef)el, one, sizeof(one), kCFStringEncodingUTF8)) {
                    int w = snprintf(out + pos, cap - pos, "%s%s", pos > 0 ? ", " : "", one);
                    if (w > 0 && pos + (size_t)w < cap) pos += (size_t)w;
                }
            }
        }
    } else if (tid == CFNumberGetTypeID()) {
        long long n = 0;
        if (CFNumberGetValue((CFNumberRef)val, kCFNumberLongLongType, &n) && n > 0) {
            snprintf(out, cap, "%lld", n);
        }
    }
    CFRelease(val);
    for (size_t i = 0; out[i]; i++) {
        if (out[i] == '\t' || out[i] == '\n' || out[i] == '\r') out[i] = ' ';
    }
}

static void snapshot_query_results(MDQueryRef q, uint64_t gen, int is_done) {
    if (!q) return;
    MDQueryDisableUpdates(q);
    CFIndex count = MDQueryGetResultCount(q);
    if (count > 500) count = 500;

    size_t cap = (size_t)(count * 220 + 512);
    char *out = (char *)malloc(cap);
    size_t len = 0;

    if (out) {
        for (CFIndex i = 0; i < count; i++) {
            MDItemRef item = (MDItemRef)MDQueryGetResultAtIndex(q, i);
            if (!item) continue;
            // kMDItemPath is a synthesized attribute (not in mds valueListAttrs), so read it from MDItemRef.
            CFStringRef path_cf = (CFStringRef)MDItemCopyAttribute(item, kMDItemPath);
            if (!path_cf || CFGetTypeID(path_cf) != CFStringGetTypeID()) {
                if (path_cf) CFRelease(path_cf);
                continue;
            }
            char path_buf[2048];
            Boolean ok = CFStringGetCString(path_cf, path_buf, sizeof(path_buf), kCFStringEncodingUTF8);
            CFRelease(path_cf);
            if (!ok || path_buf[0] == '\0') continue;

            char kind_buf[128];
            kind_buf[0] = '\0';
            CFStringRef kind_cf = (CFStringRef)MDQueryGetAttributeValueOfResultAtIndex(q, kMDItemKind, i);
            if (kind_cf && CFGetTypeID(kind_cf) == CFStringGetTypeID()) {
                CFStringGetCString(kind_cf, kind_buf, sizeof(kind_buf), kCFStringEncodingUTF8);
            }

            long long sz = 0;
            CFNumberRef sz_cf = (CFNumberRef)MDQueryGetAttributeValueOfResultAtIndex(q, kMDItemFSSize, i);
            if (sz_cf && CFGetTypeID(sz_cf) == CFNumberGetTypeID()) {
                CFNumberGetValue(sz_cf, kCFNumberLongLongType, &sz);
            }

            long long mod_ep = query_date_epoch(q, kMDItemFSContentChangeDate, i);
            long long cre_ep = query_date_epoch(q, kMDItemFSCreationDate, i);
            long long used_ep = query_date_epoch(q, kMDItemLastUsedDate, i);

            char tags_buf[256];
            tags_buf[0] = '\0';
            CFArrayRef tags_cf = (CFArrayRef)MDQueryGetAttributeValueOfResultAtIndex(q, CFSTR("kMDItemUserTags"), i);
            if (tags_cf && CFGetTypeID(tags_cf) == CFArrayGetTypeID()) {
                CFIndex tc = CFArrayGetCount(tags_cf);
                size_t tlen = 0;
                for (CFIndex ti = 0; ti < tc && ti < 6; ti++) {
                    CFStringRef ts = (CFStringRef)CFArrayGetValueAtIndex(tags_cf, ti);
                    if (ts && CFGetTypeID(ts) == CFStringGetTypeID()) {
                        char one[64];
                        if (CFStringGetCString(ts, one, sizeof(one), kCFStringEncodingUTF8)) {
                            int w = snprintf(tags_buf + tlen, sizeof(tags_buf) - tlen, "%s%s", tlen > 0 ? "," : "", one);
                            if (w > 0 && tlen + (size_t)w < sizeof(tags_buf)) tlen += (size_t)w;
                        }
                    }
                }
            }

            char mod_s[48], cre_s[48], used_s[48];
            format_epoch((time_t)mod_ep, mod_s, sizeof(mod_s));
            format_epoch((time_t)cre_ep, cre_s, sizeof(cre_s));
            format_epoch((time_t)used_ep, used_s, sizeof(used_s));

            char authors_b[128], dims_b[48], dur_b[32], pages_b[24], title_b[128], creator_b[96];
            char wf_b[160], codecs_b[96], abr_b[32], vbr_b[32], cspace_b[48], cam_b[96], kw_b[128], cmt_b[128];
            authors_b[0] = dims_b[0] = dur_b[0] = pages_b[0] = title_b[0] = creator_b[0] = '\0';
            wf_b[0] = codecs_b[0] = abr_b[0] = vbr_b[0] = cspace_b[0] = cam_b[0] = kw_b[0] = cmt_b[0] = '\0';

            uint64_t emask = g_hub.extra_mask;
            if (emask != 0 && item) {
                if (emask & (1ULL << 0)) mditem_copy_str(item, kMDItemAuthors, authors_b, sizeof(authors_b));
            }
            if (item && (emask & (1ULL << 1))) {
                CFNumberRef pw_cf = (CFNumberRef)MDItemCopyAttribute(item, kMDItemPixelWidth);
                CFNumberRef ph_cf = (CFNumberRef)MDItemCopyAttribute(item, kMDItemPixelHeight);
                if (pw_cf && ph_cf && CFGetTypeID(pw_cf) == CFNumberGetTypeID() && CFGetTypeID(ph_cf) == CFNumberGetTypeID()) {
                    long long wv = 0, hv = 0;
                    if (CFNumberGetValue(pw_cf, kCFNumberLongLongType, &wv) && CFNumberGetValue(ph_cf, kCFNumberLongLongType, &hv) && wv > 0 && hv > 0) {
                        snprintf(dims_b, sizeof(dims_b), "%lld x %lld", wv, hv);
                    }
                }
                if (pw_cf) CFRelease(pw_cf);
                if (ph_cf) CFRelease(ph_cf);
            }
            if (emask & (1ULL << 2)) {
                CFNumberRef dur_cf = (CFNumberRef)MDItemCopyAttribute(item, kMDItemDurationSeconds);
                if (dur_cf && CFGetTypeID(dur_cf) == CFNumberGetTypeID()) {
                    double dsec = 0.0;
                    if (CFNumberGetValue(dur_cf, kCFNumberDoubleType, &dsec) && dsec > 0.0) {
                        long long tot = (long long)(dsec + 0.5);
                        long long m = tot / 60;
                        long long r = tot % 60;
                        if (m >= 60) snprintf(dur_b, sizeof(dur_b), "%lld:%02lld:%02lld", m / 60, m % 60, r);
                        else snprintf(dur_b, sizeof(dur_b), "%lld:%02lld", m, r);
                    }
                }
                if (dur_cf) CFRelease(dur_cf);
            }
            if (emask & (1ULL << 3)) mditem_copy_str(item, kMDItemNumberOfPages, pages_b, sizeof(pages_b));
            if (emask & (1ULL << 4)) mditem_copy_str(item, kMDItemTitle, title_b, sizeof(title_b));
            if (emask & (1ULL << 5)) mditem_copy_str(item, kMDItemCreator, creator_b, sizeof(creator_b));
            if (emask & (1ULL << 6)) mditem_copy_str(item, kMDItemWhereFroms, wf_b, sizeof(wf_b));
            if (emask & (1ULL << 7)) mditem_copy_str(item, kMDItemCodecs, codecs_b, sizeof(codecs_b));
            if (emask & (1ULL << 8)) mditem_copy_str(item, kMDItemAudioBitRate, abr_b, sizeof(abr_b));
            if (emask & (1ULL << 9)) mditem_copy_str(item, kMDItemVideoBitRate, vbr_b, sizeof(vbr_b));
            if (emask & (1ULL << 10)) mditem_copy_str(item, kMDItemColorSpace, cspace_b, sizeof(cspace_b));
            if (emask & (1ULL << 11)) mditem_copy_str(item, kMDItemAcquisitionModel, cam_b, sizeof(cam_b));
            if (emask & (1ULL << 12)) mditem_copy_str(item, kMDItemKeywords, kw_b, sizeof(kw_b));
            if (emask & (1ULL << 13)) mditem_copy_str(item, kMDItemFinderComment, cmt_b, sizeof(cmt_b));

            char meta_line[2048];
            snprintf(meta_line, sizeof(meta_line),
                "\t%s\t%lld\t%lld\t%s\t%lld\t%s\t%lld\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n",
                kind_buf, sz, mod_ep, mod_s, cre_ep, cre_s, used_ep, used_s, tags_buf,
                authors_b, dims_b, dur_b, pages_b, title_b, creator_b, wf_b, codecs_b,
                abr_b, vbr_b, cspace_b, cam_b, kw_b, cmt_b);

            append_str_sanitized(&out, &len, &cap, path_buf);
            size_t mlen = strlen(meta_line);
            if (len + mlen + 2 >= cap) {
                cap = (cap + mlen + 1024) * 2;
                char *next = (char *)realloc(out, cap);
                if (!next) break;
                out = next;
            }
            memcpy(out + len, meta_line, mlen);
            len += mlen;
        }
        out[len] = '\0';
    }
    MDQueryEnableUpdates(q);

    pthread_mutex_lock(&g_hub.mu);
    if (g_hub.active_gen == gen) {
        free(g_hub.buf);
        g_hub.buf = out;
        g_hub.buf_len = len;
        g_hub.data_rev++;
        if (is_done) {
            g_hub.done = 1;
        }
    } else {
        free(out);
    }
    pthread_mutex_unlock(&g_hub.mu);
}

static void on_mdquery_progress(CFNotificationCenterRef center, void *observer, CFNotificationName name, const void *object, CFDictionaryRef userInfo) {
    (void)center; (void)name; (void)userInfo;
    uint64_t gen = (uint64_t)(uintptr_t)observer;
    MDQueryRef q = (MDQueryRef)object;
    CFIndex count = MDQueryGetResultCount(q);
    int reached_cap = (count >= 400) ? 1 : 0;
    snapshot_query_results(q, gen, reached_cap);
    if (reached_cap) {
        MDQueryStop(q);
    }
}

static void on_mdquery_finish(CFNotificationCenterRef center, void *observer, CFNotificationName name, const void *object, CFDictionaryRef userInfo) {
    (void)center; (void)name; (void)userInfo;
    uint64_t gen = (uint64_t)(uintptr_t)observer;
    MDQueryRef q = (MDQueryRef)object;
    snapshot_query_results(q, gen, 1);
    MDQueryStop(q);
}

static void stop_active_locked(void) {
    if (g_hub.active_query) {
        MDQueryRef old_q = g_hub.active_query;
        uint64_t old_gen = g_hub.active_gen;
        g_hub.active_query = NULL;
        CFNotificationCenterRef nc = CFNotificationCenterGetLocalCenter();
        CFNotificationCenterRemoveObserver(nc, (void *)(uintptr_t)old_gen, kMDQueryProgressNotification, old_q);
        CFNotificationCenterRemoveObserver(nc, (void *)(uintptr_t)old_gen, kMDQueryDidFinishNotification, old_q);
        MDQueryStop(old_q);
        CFRelease(old_q);
    }
}

uint64_t ts_mdquery_start(const uint8_t *query_ptr, size_t query_len, const uint8_t *scopes_ptr, size_t scopes_len, uint64_t max_count) {
    ensure_queue();

    char *qcopy = (char *)malloc(query_len + 1);
    if (!qcopy) return 0;
    memcpy(qcopy, query_ptr, query_len);
    qcopy[query_len] = '\0';

    char *scopy = NULL;
    if (scopes_ptr && scopes_len > 0) {
        scopy = (char *)malloc(scopes_len + 1);
        if (scopy) {
            memcpy(scopy, scopes_ptr, scopes_len);
            scopy[scopes_len] = '\0';
        }
    }

    pthread_mutex_lock(&g_hub.mu);
    stop_active_locked();
    uint64_t gen = ++g_hub.active_gen;
    g_hub.done = 0;
    g_hub.failed = 0;
    free(g_hub.buf);
    g_hub.buf = NULL;
    g_hub.buf_len = 0;
    g_hub.data_rev++;
    pthread_mutex_unlock(&g_hub.mu);

    dispatch_async(g_hub.queue, ^{
        pthread_mutex_lock(&g_hub.mu);
        if (g_hub.active_gen != gen) {
            pthread_mutex_unlock(&g_hub.mu);
            free(qcopy);
            free(scopy);
            return;
        }
        pthread_mutex_unlock(&g_hub.mu);

        CFStringRef qs = CFStringCreateWithCString(kCFAllocatorDefault, qcopy, kCFStringEncodingUTF8);
        free(qcopy);
        if (!qs) {
            free(scopy);
            pthread_mutex_lock(&g_hub.mu);
            if (g_hub.active_gen == gen) { g_hub.failed = 1; g_hub.done = 1; g_hub.data_rev++; }
            pthread_mutex_unlock(&g_hub.mu);
            return;
        }

        // Bulk-prefetch core table columns in one mds batch via valueListAttrs
        // (kMDItemPath is fetched per-item from MDItemRef; the 6 metadata attrs come from RAM).
        const void *val_attrs[] = {
            kMDItemKind,
            kMDItemFSSize,
            kMDItemFSContentChangeDate,
            kMDItemFSCreationDate,
            kMDItemLastUsedDate,
            CFSTR("kMDItemUserTags"),
        };
        CFArrayRef prefetch_attrs = CFArrayCreate(kCFAllocatorDefault, val_attrs, 6, &kCFTypeArrayCallBacks);
        MDQueryRef q = MDQueryCreate(kCFAllocatorDefault, qs, prefetch_attrs, NULL);
        if (prefetch_attrs) CFRelease(prefetch_attrs);
        CFRelease(qs);
        if (!q) {
            free(scopy);
            pthread_mutex_lock(&g_hub.mu);
            if (g_hub.active_gen == gen) { g_hub.failed = 1; g_hub.done = 1; g_hub.data_rev++; }
            pthread_mutex_unlock(&g_hub.mu);
            return;
        }

        // Apply explicit folder scopes only when narrower than Home (computer/home queries stay O(1) fast).
        if (scopy && scopy[0] != '\0') {
            CFMutableArrayRef arr = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
            char *saveptr = NULL;
            char *tok = strtok_r(scopy, "\n", &saveptr);
            while (tok) {
                if (tok[0] != '\0') {
                    CFStringRef sc = CFStringCreateWithCString(kCFAllocatorDefault, tok, kCFStringEncodingUTF8);
                    if (sc) {
                        CFArrayAppendValue(arr, sc);
                        CFRelease(sc);
                    }
                }
                tok = strtok_r(NULL, "\n", &saveptr);
            }
            if (CFArrayGetCount(arr) > 0) {
                MDQuerySetSearchScope(q, arr, 0);
            }
            CFRelease(arr);
        }
        free(scopy);

        CFIndex cap = (max_count > 0 && max_count <= 2000) ? (CFIndex)max_count : 400;
        MDQuerySetMaxCount(q, cap);
        MDQuerySetDispatchQueue(q, g_hub.queue);

        MDQueryBatchingParams bp = {
            .first_max_num = 60,
            .first_max_ms = 50,
            .progress_max_num = 250,
            .progress_max_ms = 120,
            .update_max_num = 500,
            .update_max_ms = 300,
        };
        MDQuerySetBatchingParameters(q, bp);

        CFNotificationCenterRef nc = CFNotificationCenterGetLocalCenter();
        CFNotificationCenterAddObserver(nc, (void *)(uintptr_t)gen, on_mdquery_progress, kMDQueryProgressNotification, q, CFNotificationSuspensionBehaviorCoalesce);
        CFNotificationCenterAddObserver(nc, (void *)(uintptr_t)gen, on_mdquery_finish, kMDQueryDidFinishNotification, q, CFNotificationSuspensionBehaviorDeliverImmediately);

        pthread_mutex_lock(&g_hub.mu);
        if (g_hub.active_gen != gen) {
            pthread_mutex_unlock(&g_hub.mu);
            CFNotificationCenterRemoveObserver(nc, (void *)(uintptr_t)gen, kMDQueryProgressNotification, q);
            CFNotificationCenterRemoveObserver(nc, (void *)(uintptr_t)gen, kMDQueryDidFinishNotification, q);
            CFRelease(q);
            return;
        }
        g_hub.active_query = q;
        pthread_mutex_unlock(&g_hub.mu);

        Boolean started = MDQueryExecute(q, kMDQueryWantsUpdates);
        if (!started) {
            pthread_mutex_lock(&g_hub.mu);
            if (g_hub.active_gen == gen) { g_hub.failed = 1; g_hub.done = 1; g_hub.data_rev++; }
            pthread_mutex_unlock(&g_hub.mu);
        }
    });

    return gen;
}

// Polls the active search snapshot.
// status_out[0] = done (0/1), status_out[1] = failed (0/1), status_out[2] = changed (0/1)
// rev_inout[0] = last seen data_rev (updated in place)
// Returns number of bytes copied into out_buf.
uint64_t ts_mdquery_poll(uint64_t gen, uint64_t *rev_inout, uint8_t *out_buf, size_t out_cap, uint8_t *status_out, size_t status_len) {
    uint64_t copied = 0;
    if (status_len >= 3) {
        status_out[0] = 0;
        status_out[1] = 0;
        status_out[2] = 0;
    }
    pthread_mutex_lock(&g_hub.mu);
    if (g_hub.active_gen != gen) {
        if (status_len >= 3) status_out[0] = 1;
        pthread_mutex_unlock(&g_hub.mu);
        return 0;
    }
    uint64_t cur_rev = g_hub.data_rev;
    if (status_len >= 3) {
        status_out[0] = (uint8_t)g_hub.done;
        status_out[1] = (uint8_t)g_hub.failed;
    }
    if (rev_inout && cur_rev != rev_inout[0]) {
        rev_inout[0] = cur_rev;
        if (status_len >= 3) status_out[2] = 1;
        if (g_hub.buf && g_hub.buf_len > 0 && out_buf && out_cap > 0) {
            copied = g_hub.buf_len < out_cap ? g_hub.buf_len : out_cap;
            memcpy(out_buf, g_hub.buf, copied);
        }
    }
    pthread_mutex_unlock(&g_hub.mu);
    return copied;
}

void ts_mdquery_stop(void) {
    pthread_mutex_lock(&g_hub.mu);
    stop_active_locked();
    g_hub.done = 1;
    pthread_mutex_unlock(&g_hub.mu);
}

// ---------- FAST FILE METADATA (stat + Spotlight MDItem, <1ms) ----------

static void format_epoch(time_t t, char *out, size_t cap) {
    if (t <= 0) { out[0] = '\0'; return; }
    struct tm tm_val;
    localtime_r(&t, &tm_val);
    strftime(out, cap, "%d %b %Y, %H:%M", &tm_val);
}

static void append_kv(char *dst, size_t cap, size_t *len, const char *key, const char *val) {
    if (!val || val[0] == '\0') return;
    int n = snprintf(dst + *len, cap - *len, "%s=%s\n", key, val);
    if (n > 0 && *len + (size_t)n < cap) {
        *len += (size_t)n;
    }
}

uint64_t ts_file_meta(const uint8_t *path_ptr, size_t path_len, uint8_t *out_buf, size_t out_cap) {
    if (!path_ptr || path_len == 0 || !out_buf || out_cap < 64) return 0;
    char path[2048];
    size_t plen = path_len < sizeof(path) - 1 ? path_len : sizeof(path) - 1;
    memcpy(path, path_ptr, plen);
    path[plen] = '\0';

    char *dst = (char *)out_buf;
    size_t len = 0;
    dst[0] = '\0';

    struct stat st;
    if (stat(path, &st) == 0) {
        char num[64];
        snprintf(num, sizeof(num), "%llu", (unsigned long long)st.st_size);
        append_kv(dst, out_cap, &len, "size", num);
        append_kv(dst, out_cap, &len, "is_dir", S_ISDIR(st.st_mode) ? "1" : "0");
        char mtime[64], ctime_s[64];
        format_epoch(st.st_mtime, mtime, sizeof(mtime));
        format_epoch(st.st_birthtime, ctime_s, sizeof(ctime_s));
        append_kv(dst, out_cap, &len, "modified", mtime);
        append_kv(dst, out_cap, &len, "created", ctime_s);
    }

    CFStringRef pcf = CFStringCreateWithCString(kCFAllocatorDefault, path, kCFStringEncodingUTF8);
    if (pcf) {
        MDItemRef item = MDItemCreate(kCFAllocatorDefault, pcf);
        CFRelease(pcf);
        if (item) {
            CFStringRef kind = (CFStringRef)MDItemCopyAttribute(item, kMDItemKind);
            if (kind && CFGetTypeID(kind) == CFStringGetTypeID()) {
                char kbuf[256];
                if (CFStringGetCString(kind, kbuf, sizeof(kbuf), kCFStringEncodingUTF8)) {
                    append_kv(dst, out_cap, &len, "kind", kbuf);
                }
            }
            if (kind) CFRelease(kind);

            CFNumberRef pages = (CFNumberRef)MDItemCopyAttribute(item, kMDItemNumberOfPages);
            if (pages && CFGetTypeID(pages) == CFNumberGetTypeID()) {
                long long pv = 0;
                if (CFNumberGetValue(pages, kCFNumberLongLongType, &pv) && pv > 0) {
                    char pbuf[64];
                    snprintf(pbuf, sizeof(pbuf), "%lld", pv);
                    append_kv(dst, out_cap, &len, "pages", pbuf);
                }
            }
            if (pages) CFRelease(pages);

            CFNumberRef pw = (CFNumberRef)MDItemCopyAttribute(item, kMDItemPixelWidth);
            CFNumberRef ph = (CFNumberRef)MDItemCopyAttribute(item, kMDItemPixelHeight);
            if (pw && ph && CFGetTypeID(pw) == CFNumberGetTypeID() && CFGetTypeID(ph) == CFNumberGetTypeID()) {
                long long wv = 0, hv = 0;
                if (CFNumberGetValue(pw, kCFNumberLongLongType, &wv) && CFNumberGetValue(ph, kCFNumberLongLongType, &hv) && wv > 0 && hv > 0) {
                    char dbuf[64];
                    snprintf(dbuf, sizeof(dbuf), "%lld x %lld", wv, hv);
                    append_kv(dst, out_cap, &len, "dims", dbuf);
                }
            }
            if (pw) CFRelease(pw);
            if (ph) CFRelease(ph);

            CFDateRef last_used = (CFDateRef)MDItemCopyAttribute(item, kMDItemLastUsedDate);
            if (last_used && CFGetTypeID(last_used) == CFDateGetTypeID()) {
                CFAbsoluteTime at = CFDateGetAbsoluteTime(last_used);
                time_t ep = (time_t)(at + kCFAbsoluteTimeIntervalSince1970);
                char lbuf[64];
                format_epoch(ep, lbuf, sizeof(lbuf));
                append_kv(dst, out_cap, &len, "last_opened", lbuf);
            }
            if (last_used) CFRelease(last_used);

            CFNumberRef dur = (CFNumberRef)MDItemCopyAttribute(item, kMDItemDurationSeconds);
            if (dur && CFGetTypeID(dur) == CFNumberGetTypeID()) {
                double secs = 0.0;
                if (CFNumberGetValue(dur, kCFNumberDoubleType, &secs) && secs > 0.0) {
                    long long total = (long long)(secs + 0.5);
                    long long mins = total / 60;
                    long long rem = total % 60;
                    char dbuf[64];
                    if (mins >= 60) {
                        snprintf(dbuf, sizeof(dbuf), "%lld:%02lld:%02lld", mins / 60, mins % 60, rem);
                    } else {
                        snprintf(dbuf, sizeof(dbuf), "%lld:%02lld", mins, rem);
                    }
                    append_kv(dst, out_cap, &len, "duration", dbuf);
                    char sbuf[32];
                    snprintf(sbuf, sizeof(sbuf), "%lld", total);
                    append_kv(dst, out_cap, &len, "duration_secs", sbuf);
                }
            }
            if (dur) CFRelease(dur);

            char cdbuf[160];
            mditem_copy_str(item, kMDItemCodecs, cdbuf, sizeof(cdbuf));
            if (cdbuf[0] != '\0') {
                append_kv(dst, out_cap, &len, "codecs", cdbuf);
            }

            CFArrayRef authors = (CFArrayRef)MDItemCopyAttribute(item, kMDItemAuthors);
            if (authors && CFGetTypeID(authors) == CFArrayGetTypeID()) {
                CFIndex ac = CFArrayGetCount(authors);
                char abuf[256];
                size_t alen = 0;
                abuf[0] = '\0';
                for (CFIndex i = 0; i < ac && i < 4; i++) {
                    CFStringRef as = (CFStringRef)CFArrayGetValueAtIndex(authors, i);
                    if (as && CFGetTypeID(as) == CFStringGetTypeID()) {
                        char one[128];
                        if (CFStringGetCString(as, one, sizeof(one), kCFStringEncodingUTF8)) {
                            int w = snprintf(abuf + alen, sizeof(abuf) - alen, "%s%s", alen > 0 ? ", " : "", one);
                            if (w > 0 && alen + (size_t)w < sizeof(abuf)) alen += (size_t)w;
                        }
                    }
                }
                append_kv(dst, out_cap, &len, "authors", abuf);
            }
            if (authors) CFRelease(authors);

            CFArrayRef wf = (CFArrayRef)MDItemCopyAttribute(item, kMDItemWhereFroms);
            if (wf && CFGetTypeID(wf) == CFArrayGetTypeID() && CFArrayGetCount(wf) > 0) {
                CFStringRef w0 = (CFStringRef)CFArrayGetValueAtIndex(wf, 0);
                if (w0 && CFGetTypeID(w0) == CFStringGetTypeID()) {
                    char wbuf[256];
                    if (CFStringGetCString(w0, wbuf, sizeof(wbuf), kCFStringEncodingUTF8)) {
                        append_kv(dst, out_cap, &len, "where_from", wbuf);
                    }
                }
            }
            if (wf) CFRelease(wf);

            CFArrayRef tags = (CFArrayRef)MDItemCopyAttribute(item, CFSTR("kMDItemUserTags"));
            if (tags && CFGetTypeID(tags) == CFArrayGetTypeID()) {
                CFIndex tc = CFArrayGetCount(tags);
                char tbuf[512];
                size_t tlen = 0;
                tbuf[0] = '\0';
                for (CFIndex i = 0; i < tc && i < 12; i++) {
                    CFStringRef ts = (CFStringRef)CFArrayGetValueAtIndex(tags, i);
                    if (ts && CFGetTypeID(ts) == CFStringGetTypeID()) {
                        char one[128];
                        if (CFStringGetCString(ts, one, sizeof(one), kCFStringEncodingUTF8)) {
                            int w = snprintf(tbuf + tlen, sizeof(tbuf) - tlen, "%s%s", tlen > 0 ? "," : "", one);
                            if (w > 0 && tlen + (size_t)w < sizeof(tbuf)) tlen += (size_t)w;
                        }
                    }
                }
                append_kv(dst, out_cap, &len, "tags", tbuf);
            }
            if (tags) CFRelease(tags);

            CFRelease(item);
        }
    }
    return (uint64_t)len;
}

// ---------- ASYNC BACKGROUND TEXT PREVIEW (for PDFs, Office, RTF, etc.) ----------

typedef struct {
    pthread_mutex_t mu;
    uint64_t gen;
    int done;
    char *text;
    size_t text_len;
    dispatch_queue_t queue;
} PreviewHub;

static PreviewHub g_pv = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .gen = 0,
    .done = 1,
    .text = NULL,
    .text_len = 0,
    .queue = NULL,
};

static void ensure_pv_queue(void) {
    if (!g_pv.queue) {
        g_pv.queue = dispatch_queue_create("com.torpedo.preview", DISPATCH_QUEUE_SERIAL);
    }
}

uint64_t ts_preview_start(const uint8_t *path_ptr, size_t path_len) {
    ensure_pv_queue();
    char *pcopy = (char *)malloc(path_len + 1);
    if (!pcopy) return 0;
    memcpy(pcopy, path_ptr, path_len);
    pcopy[path_len] = '\0';

    pthread_mutex_lock(&g_pv.mu);
    uint64_t gen = ++g_pv.gen;
    g_pv.done = 0;
    free(g_pv.text);
    g_pv.text = NULL;
    g_pv.text_len = 0;
    pthread_mutex_unlock(&g_pv.mu);

    dispatch_async(g_pv.queue, ^{
        pthread_mutex_lock(&g_pv.mu);
        if (g_pv.gen != gen) {
            pthread_mutex_unlock(&g_pv.mu);
            free(pcopy);
            return;
        }
        pthread_mutex_unlock(&g_pv.mu);

        // Build safe shell-free pipe via posix_spawn / popen with single-quote escaping
        size_t esc_cap = strlen(pcopy) * 4 + 64;
        char *cmd = (char *)malloc(esc_cap);
        size_t pos = 0;
        pos += (size_t)snprintf(cmd + pos, esc_cap - pos, "/usr/bin/mdimport -t -d3 '");
        for (const char *c = pcopy; *c; c++) {
            if (*c == '\'') {
                pos += (size_t)snprintf(cmd + pos, esc_cap - pos, "'\\''");
            } else if (pos + 2 < esc_cap) {
                cmd[pos++] = *c;
            }
        }
        pos += (size_t)snprintf(cmd + pos, esc_cap - pos, "' 2>&1");
        free(pcopy);

        FILE *fp = popen(cmd, "r");
        free(cmd);

        size_t cap = 65536;
        char *buf = (char *)malloc(cap);
        size_t len = 0;
        if (fp && buf) {
            char chunk[4096];
            while (fgets(chunk, sizeof(chunk), fp) != NULL) {
                size_t clen = strlen(chunk);
                if (len + clen + 1 >= cap) {
                    if (cap >= 262144) break;
                    cap *= 2;
                    char *nb = (char *)realloc(buf, cap);
                    if (!nb) break;
                    buf = nb;
                }
                memcpy(buf + len, chunk, clen);
                len += clen;
            }
            buf[len] = '\0';
        }
        if (fp) pclose(fp);

        pthread_mutex_lock(&g_pv.mu);
        if (g_pv.gen == gen) {
            free(g_pv.text);
            g_pv.text = buf;
            g_pv.text_len = len;
            g_pv.done = 1;
        } else {
            free(buf);
        }
        pthread_mutex_unlock(&g_pv.mu);
    });

    return gen;
}

uint64_t ts_preview_poll(uint64_t gen, uint8_t *out_buf, size_t out_cap, uint8_t *done_out, size_t done_len) {
    uint64_t copied = 0;
    if (done_len >= 1) done_out[0] = 0;
    pthread_mutex_lock(&g_pv.mu);
    if (g_pv.gen != gen) {
        if (done_len >= 1) done_out[0] = 1;
        pthread_mutex_unlock(&g_pv.mu);
        return 0;
    }
    if (done_len >= 1) done_out[0] = (uint8_t)g_pv.done;
    if (g_pv.done && g_pv.text && g_pv.text_len > 0 && out_buf && out_cap > 0) {
        copied = g_pv.text_len < out_cap ? g_pv.text_len : out_cap;
        memcpy(out_buf, g_pv.text, copied);
    }
    pthread_mutex_unlock(&g_pv.mu);
    return copied;
}

// ---------- NATIVE MACOS FINDER FOLDER PICKER (NON-BLOCKING) ----------

typedef struct {
    pthread_mutex_t mu;
    uint64_t gen;
    int done;
    char path[2048];
    dispatch_queue_t queue;
} PickerHub;

static PickerHub g_pick = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .gen = 0,
    .done = 1,
    .path = {0},
    .queue = NULL,
};

static id objc_str(const char *s);

uint64_t ts_pick_folder_start(const uint8_t *prompt_ptr, size_t prompt_len) {
    char *prompt = (char *)malloc(prompt_len + 1);
    if (!prompt) return 0;
    memcpy(prompt, prompt_ptr, prompt_len);
    prompt[prompt_len] = '\0';

    pthread_mutex_lock(&g_pick.mu);
    uint64_t gen = ++g_pick.gen;
    g_pick.done = 0;
    g_pick.path[0] = '\0';
    pthread_mutex_unlock(&g_pick.mu);

    // Run native NSOpenPanel on main thread so Escape, Cmd+., and Cmd+Shift+G work natively.
    dispatch_async(dispatch_get_main_queue(), ^{
        Class panel_cls = objc_getClass("NSOpenPanel");
        Class nsapp_cls = objc_getClass("NSApplication");
        id panel = panel_cls ? ((id (*)(id, SEL))objc_msgSend)((id)panel_cls, sel_registerName("openPanel")) : NULL;
        id app = nsapp_cls ? ((id (*)(id, SEL))objc_msgSend)((id)nsapp_cls, sel_registerName("sharedApplication")) : NULL;
        if (!panel) {
            free(prompt);
            pthread_mutex_lock(&g_pick.mu);
            if (g_pick.gen == gen) { g_pick.done = 1; }
            pthread_mutex_unlock(&g_pick.mu);
            return;
        }
        ((void (*)(id, SEL, BOOL))objc_msgSend)(panel, sel_registerName("setCanChooseFiles:"), NO);
        ((void (*)(id, SEL, BOOL))objc_msgSend)(panel, sel_registerName("setCanChooseDirectories:"), YES);
        ((void (*)(id, SEL, BOOL))objc_msgSend)(panel, sel_registerName("setAllowsMultipleSelection:"), NO);
        ((void (*)(id, SEL, BOOL))objc_msgSend)(panel, sel_registerName("setCanCreateDirectories:"), YES);
        ((void (*)(id, SEL, id))objc_msgSend)(panel, sel_registerName("setMessage:"), objc_str(prompt));
        ((void (*)(id, SEL, id))objc_msgSend)(panel, sel_registerName("setPrompt:"), objc_str("Choose"));
        free(prompt);

        if (app) {
            ((void (*)(id, SEL, BOOL))objc_msgSend)(app, sel_registerName("activateIgnoringOtherApps:"), YES);
        }

        void (^handler)(long) = ^(long resp) {
            char buf[2048];
            buf[0] = '\0';
            if (resp == 1) { // NSModalResponseOK
                id url = ((id (*)(id, SEL))objc_msgSend)(panel, sel_registerName("URL"));
                id path_s = url ? ((id (*)(id, SEL))objc_msgSend)(url, sel_registerName("path")) : NULL;
                const char *utf8 = path_s ? ((const char *(*)(id, SEL))objc_msgSend)(path_s, sel_registerName("UTF8String")) : NULL;
                if (utf8) {
                    strncpy(buf, utf8, sizeof(buf) - 1);
                    buf[sizeof(buf) - 1] = '\0';
                    size_t l = strlen(buf);
                    if (l > 1 && buf[l - 1] == '/') buf[--l] = '\0';
                }
            }
            pthread_mutex_lock(&g_pick.mu);
            if (g_pick.gen == gen) {
                strncpy(g_pick.path, buf, sizeof(g_pick.path) - 1);
                g_pick.path[sizeof(g_pick.path) - 1] = '\0';
                g_pick.done = 1;
            }
            pthread_mutex_unlock(&g_pick.mu);
        };

        id key_win = app ? ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("keyWindow")) : NULL;
        if (key_win) {
            ((void (*)(id, SEL, id, void (^)(long)))objc_msgSend)(
                panel, sel_registerName("beginSheetModalForWindow:completionHandler:"), key_win, handler);
        } else {
            ((void (*)(id, SEL, void (^)(long)))objc_msgSend)(
                panel, sel_registerName("beginWithCompletionHandler:"), handler);
        }
    });

    return gen;
}

uint64_t ts_pick_folder_poll(uint64_t gen, uint8_t *out_buf, size_t out_cap, uint8_t *done_out, size_t done_len) {
    uint64_t copied = 0;
    if (done_len >= 1) done_out[0] = 0;
    pthread_mutex_lock(&g_pick.mu);
    if (g_pick.gen != gen) {
        if (done_len >= 1) done_out[0] = 1;
        pthread_mutex_unlock(&g_pick.mu);
        return 0;
    }
    if (done_len >= 1) done_out[0] = (uint8_t)g_pick.done;
    if (g_pick.done && g_pick.path[0] != '\0' && out_buf && out_cap > 0) {
        size_t l = strlen(g_pick.path);
        copied = l < out_cap ? l : out_cap;
        memcpy(out_buf, g_pick.path, copied);
    }
    pthread_mutex_unlock(&g_pick.mu);
    return copied;
}

// ---------- ASYNC QUICKLOOK / PDF / IMAGE THUMBNAIL RENDERER (RGBA8) ----------

typedef struct {
    pthread_mutex_t mu;
    uint64_t gen;
    int done;
    uint32_t w;
    uint32_t h;
    uint8_t *rgba;
    size_t rgba_len;
    dispatch_queue_t queue;
} ThumbHub;

static ThumbHub g_thumb = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .gen = 0,
    .done = 1,
    .w = 0,
    .h = 0,
    .rgba = NULL,
    .rgba_len = 0,
    .queue = NULL,
};

static int has_ci_suffix(const char *s, const char *suf) {
    size_t sl = strlen(s), sufl = strlen(suf);
    if (sl < sufl) return 0;
    return strcasecmp(s + sl - sufl, suf) == 0;
}

static uint8_t *render_cgimage_rgba(CGImageRef img, uint32_t max_w, uint32_t max_h, uint32_t *out_w, uint32_t *out_h) {
    if (!img) return NULL;
    size_t iw = CGImageGetWidth(img);
    size_t ih = CGImageGetHeight(img);
    if (iw == 0 || ih == 0) return NULL;

    double sx = (double)max_w / (double)iw;
    double sy = (double)max_h / (double)ih;
    double sc = sx < sy ? sx : sy;
    if (sc > 1.0) sc = 1.0;

    uint32_t tw = (uint32_t)(iw * sc);
    uint32_t th = (uint32_t)(ih * sc);
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;

    size_t bytes = (size_t)tw * (size_t)th * 4;
    uint8_t *buf = (uint8_t *)calloc(1, bytes);
    if (!buf) return NULL;

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(
        buf, tw, th, 8, tw * 4, cs,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big
    );
    CGColorSpaceRelease(cs);
    if (!ctx) { free(buf); return NULL; }

    CGContextSetRGBFillColor(ctx, 1.0, 1.0, 1.0, 1.0);
    CGContextFillRect(ctx, CGRectMake(0, 0, tw, th));
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextDrawImage(ctx, CGRectMake(0, 0, tw, th), img);
    CGContextRelease(ctx);

    *out_w = tw;
    *out_h = th;
    return buf;
}

static uint8_t *render_pdf_page_rgba(CFURLRef url, uint32_t page_no, uint32_t max_w, uint32_t max_h, uint32_t *out_w, uint32_t *out_h) {
    CGPDFDocumentRef doc = CGPDFDocumentCreateWithURL(url);
    if (!doc) return NULL;
    size_t total = CGPDFDocumentGetNumberOfPages(doc);
    size_t idx = (page_no >= 1 && (size_t)page_no <= total) ? (size_t)page_no : 1;
    CGPDFPageRef page = CGPDFDocumentGetPage(doc, idx);
    if (!page) { CGPDFDocumentRelease(doc); return NULL; }

    CGRect box = CGPDFPageGetBoxRect(page, kCGPDFCropBox);
    if (box.size.width <= 0 || box.size.height <= 0) {
        box = CGPDFPageGetBoxRect(page, kCGPDFMediaBox);
    }
    if (box.size.width <= 0 || box.size.height <= 0) {
        CGPDFDocumentRelease(doc);
        return NULL;
    }

    double sx = (double)max_w / box.size.width;
    double sy = (double)max_h / box.size.height;
    double sc = sx < sy ? sx : sy;
    uint32_t tw = (uint32_t)(box.size.width * sc);
    uint32_t th = (uint32_t)(box.size.height * sc);
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;

    size_t bytes = (size_t)tw * (size_t)th * 4;
    uint8_t *buf = (uint8_t *)calloc(1, bytes);
    if (!buf) { CGPDFDocumentRelease(doc); return NULL; }

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(
        buf, tw, th, 8, tw * 4, cs,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big
    );
    CGColorSpaceRelease(cs);
    if (!ctx) { free(buf); CGPDFDocumentRelease(doc); return NULL; }

    CGContextSetRGBFillColor(ctx, 1.0, 1.0, 1.0, 1.0);
    CGContextFillRect(ctx, CGRectMake(0, 0, tw, th));
    CGContextScaleCTM(ctx, sc, sc);
    CGContextTranslateCTM(ctx, -box.origin.x, -box.origin.y);
    CGContextDrawPDFPage(ctx, page);
    CGContextRelease(ctx);
    CGPDFDocumentRelease(doc);

    *out_w = tw;
    *out_h = th;
    return buf;
}

static int is_video_file(const char *p) {
    return has_ci_suffix(p, ".mp4") || has_ci_suffix(p, ".mov") || has_ci_suffix(p, ".m4v") || has_ci_suffix(p, ".webm");
}

static uint8_t *render_video_frame_rgba(const char *path, uint32_t sec, uint32_t max_w, uint32_t max_h, uint32_t *out_w, uint32_t *out_h) {
    Class nsstr_cls = objc_getClass("NSString");
    Class nsurl_cls = objc_getClass("NSURL");
    Class asset_cls = objc_getClass("AVURLAsset");
    Class gen_cls = objc_getClass("AVAssetImageGenerator");
    if (!nsstr_cls || !nsurl_cls || !asset_cls || !gen_cls) return NULL;

    id pstr = ((id (*)(id, SEL, const char *))objc_msgSend)((id)nsstr_cls, sel_registerName("stringWithUTF8String:"), path);
    if (!pstr) return NULL;
    id url = ((id (*)(id, SEL, id))objc_msgSend)((id)nsurl_cls, sel_registerName("fileURLWithPath:"), pstr);
    if (!url) return NULL;
    id asset = ((id (*)(id, SEL, id, id))objc_msgSend)((id)asset_cls, sel_registerName("URLAssetWithURL:options:"), url, NULL);
    if (!asset) return NULL;
    id gen = ((id (*)(id, SEL, id))objc_msgSend)((id)gen_cls, sel_registerName("assetImageGeneratorWithAsset:"), asset);
    if (!gen) return NULL;

    ((void (*)(id, SEL, BOOL))objc_msgSend)(gen, sel_registerName("setAppliesPreferredTrackTransform:"), 1);
    ((void (*)(id, SEL, CGSize))objc_msgSend)(gen, sel_registerName("setMaximumSize:"), CGSizeMake((CGFloat)max_w, (CGFloat)max_h));
    CMTime zero_tol = CMTimeMake(1, 2);
    ((void (*)(id, SEL, CMTime))objc_msgSend)(gen, sel_registerName("setRequestedTimeToleranceBefore:"), zero_tol);
    ((void (*)(id, SEL, CMTime))objc_msgSend)(gen, sel_registerName("setRequestedTimeToleranceAfter:"), zero_tol);

    CMTime req = CMTimeMakeWithSeconds((double)sec, 600);
    CMTime actual = kCMTimeZero;
    id err = NULL;
    CGImageRef img = ((CGImageRef (*)(id, SEL, CMTime, CMTime *, id *))objc_msgSend)(
        gen, sel_registerName("copyCGImageAtTime:actualTime:error:"), req, &actual, &err
    );
    if (!img && sec > 0) {
        img = ((CGImageRef (*)(id, SEL, CMTime, CMTime *, id *))objc_msgSend)(
            gen, sel_registerName("copyCGImageAtTime:actualTime:error:"), kCMTimeZero, &actual, &err
        );
    }
    if (!img) return NULL;
    uint8_t *rgba = render_cgimage_rgba(img, max_w, max_h, out_w, out_h);
    CGImageRelease(img);
    return rgba;
}

uint64_t ts_thumb_start(const uint8_t *path_ptr, size_t path_len, uint32_t max_w, uint32_t max_h, uint32_t page_no) {
    if (!g_thumb.queue) {
        g_thumb.queue = dispatch_queue_create("com.torpedo.thumb", DISPATCH_QUEUE_SERIAL);
    }
    char *pcopy = (char *)malloc(path_len + 1);
    if (!pcopy) return 0;
    memcpy(pcopy, path_ptr, path_len);
    pcopy[path_len] = '\0';

    pthread_mutex_lock(&g_thumb.mu);
    uint64_t gen = ++g_thumb.gen;
    g_thumb.done = 0;
    g_thumb.w = 0;
    g_thumb.h = 0;
    free(g_thumb.rgba);
    g_thumb.rgba = NULL;
    g_thumb.rgba_len = 0;
    pthread_mutex_unlock(&g_thumb.mu);

    dispatch_async(g_thumb.queue, ^{
        pthread_mutex_lock(&g_thumb.mu);
        if (g_thumb.gen != gen) {
            pthread_mutex_unlock(&g_thumb.mu);
            free(pcopy);
            return;
        }
        pthread_mutex_unlock(&g_thumb.mu);

        uint32_t tw = 0, th = 0;
        uint8_t *rgba = NULL;

        CFURLRef url = CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault, (const UInt8 *)pcopy, (CFIndex)strlen(pcopy), false);
        if (url) {
            if (has_ci_suffix(pcopy, ".pdf")) {
                rgba = render_pdf_page_rgba(url, page_no, max_w, max_h, &tw, &th);
            } else if (is_video_file(pcopy)) {
                rgba = render_video_frame_rgba(pcopy, page_no, max_w, max_h, &tw, &th);
            } else {
                CGImageSourceRef src = CGImageSourceCreateWithURL(url, NULL);
                if (src && CGImageSourceGetCount(src) > 0) {
                    CFNumberRef max_px = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &max_w);
                    const void *keys[3] = {
                        kCGImageSourceCreateThumbnailFromImageAlways,
                        kCGImageSourceCreateThumbnailWithTransform,
                        kCGImageSourceThumbnailMaxPixelSize
                    };
                    const void *vals[3] = { kCFBooleanTrue, kCFBooleanTrue, max_px };
                    CFDictionaryRef opts = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                    CGImageRef img = CGImageSourceCreateThumbnailAtIndex(src, 0, opts);
                    if (img) {
                        rgba = render_cgimage_rgba(img, max_w, max_h, &tw, &th);
                        CGImageRelease(img);
                    }
                    CFRelease(opts);
                    CFRelease(max_px);
                }
                if (src) CFRelease(src);
            }
            // Fallback to native macOS Quick Look thumbnailing for videos, Office, iWork, fonts, etc.
            if (!rgba) {
                const void *qkeys[1] = { kQLThumbnailOptionIconModeKey };
                const void *qvals[1] = { kCFBooleanFalse };
                CFDictionaryRef qopts = CFDictionaryCreate(kCFAllocatorDefault, qkeys, qvals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                CGImageRef qimg = QLThumbnailImageCreate(kCFAllocatorDefault, url, CGSizeMake((CGFloat)max_w, (CGFloat)max_h), qopts);
                if (qimg) {
                    rgba = render_cgimage_rgba(qimg, max_w, max_h, &tw, &th);
                    CGImageRelease(qimg);
                }
                if (qopts) CFRelease(qopts);
            }
            CFRelease(url);
        }
        free(pcopy);

        pthread_mutex_lock(&g_thumb.mu);
        if (g_thumb.gen == gen) {
            free(g_thumb.rgba);
            g_thumb.rgba = rgba;
            g_thumb.rgba_len = rgba ? ((size_t)tw * (size_t)th * 4) : 0;
            g_thumb.w = tw;
            g_thumb.h = th;
            g_thumb.done = 1;
        } else {
            free(rgba);
        }
        pthread_mutex_unlock(&g_thumb.mu);
    });

    return gen;
}

// meta_out[0] = done (0/1), meta_out[1] = width, meta_out[2] = height
uint64_t ts_thumb_poll(uint64_t gen, uint8_t *out_rgba, size_t out_cap, uint64_t *meta_out, size_t meta_len) {
    uint64_t copied = 0;
    if (meta_len >= 3) { meta_out[0] = 0; meta_out[1] = 0; meta_out[2] = 0; }
    pthread_mutex_lock(&g_thumb.mu);
    if (g_thumb.gen != gen) {
        if (meta_len >= 3) meta_out[0] = 1;
        pthread_mutex_unlock(&g_thumb.mu);
        return 0;
    }
    if (meta_len >= 3) {
        meta_out[0] = (uint64_t)g_thumb.done;
        meta_out[1] = (uint64_t)g_thumb.w;
        meta_out[2] = (uint64_t)g_thumb.h;
    }
    if (g_thumb.done && g_thumb.rgba && g_thumb.rgba_len > 0 && out_rgba && out_cap >= g_thumb.rgba_len) {
        memcpy(out_rgba, g_thumb.rgba, g_thumb.rgba_len);
        copied = g_thumb.rgba_len;
    }
    pthread_mutex_unlock(&g_thumb.mu);
    return copied;
}



// ---------- ASYNC OPENCODE AI SEARCH BRIDGE ----------

typedef struct {
    pthread_mutex_t mu;
    uint64_t gen;
    int done;
    char *output;
    size_t output_len;
    dispatch_queue_t queue;
} AiHub;

static AiHub g_ai = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .gen = 0,
    .done = 1,
    .output = NULL,
    .output_len = 0,
    .queue = NULL,
};

uint64_t ts_ai_start(const uint8_t *prompt_ptr, size_t prompt_len) {
    if (!g_ai.queue) {
        g_ai.queue = dispatch_queue_create("com.torpedo.ai", DISPATCH_QUEUE_SERIAL);
    }
    char *pcopy = (char *)malloc(prompt_len + 1);
    if (!pcopy) return 0;
    memcpy(pcopy, prompt_ptr, prompt_len);
    pcopy[prompt_len] = '\0';

    pthread_mutex_lock(&g_ai.mu);
    uint64_t gen = ++g_ai.gen;
    g_ai.done = 0;
    free(g_ai.output);
    g_ai.output = NULL;
    g_ai.output_len = 0;
    pthread_mutex_unlock(&g_ai.mu);

    dispatch_async(g_ai.queue, ^{
        pthread_mutex_lock(&g_ai.mu);
        if (g_ai.gen != gen) {
            pthread_mutex_unlock(&g_ai.mu);
            free(pcopy);
            return;
        }
        pthread_mutex_unlock(&g_ai.mu);

        size_t esc_cap = strlen(pcopy) * 4 + 512;
        char *cmd = (char *)malloc(esc_cap);
        size_t pos = 0;
        pos += (size_t)snprintf(cmd + pos, esc_cap - pos,
            "cd \"$HOME\" && NO_COLOR=1 USER=\"${USER:-$(id -un)}\" LOGNAME=\"${LOGNAME:-$(id -un)}\" PATH=\"$HOME/.local/bin:$HOME/.bun/bin:/opt/homebrew/bin:/usr/local/bin:$PATH\" /opt/homebrew/bin/opencode run --archived --title 'Torpedo Search AI' '");
        for (const char *c = pcopy; *c; c++) {
            if (*c == '\'') {
                pos += (size_t)snprintf(cmd + pos, esc_cap - pos, "'\\''");
            } else if (pos + 2 < esc_cap) {
                cmd[pos++] = *c;
            }
        }
        pos += (size_t)snprintf(cmd + pos, esc_cap - pos, "' 2>&1");
        free(pcopy);

        FILE *fp = popen(cmd, "r");
        free(cmd);

        size_t cap = 16384;
        char *buf = (char *)malloc(cap);
        size_t len = 0;
        if (fp && buf) {
            char chunk[1024];
            while (fgets(chunk, sizeof(chunk), fp) != NULL) {
                size_t clen = strlen(chunk);
                if (len + clen + 1 >= cap) {
                    if (cap >= 131072) break;
                    cap *= 2;
                    char *nb = (char *)realloc(buf, cap);
                    if (!nb) break;
                    buf = nb;
                }
                memcpy(buf + len, chunk, clen);
                len += clen;
                buf[len] = '\0';

                // Publish live partial stream snapshot so UI can show streaming progress
                pthread_mutex_lock(&g_ai.mu);
                if (g_ai.gen == gen) {
                    char *snap = (char *)malloc(len + 1);
                    if (snap) {
                        memcpy(snap, buf, len + 1);
                        free(g_ai.output);
                        g_ai.output = snap;
                        g_ai.output_len = len;
                    }
                }
                pthread_mutex_unlock(&g_ai.mu);
            }
            buf[len] = '\0';
        }
        if (fp) pclose(fp);

        pthread_mutex_lock(&g_ai.mu);
        if (g_ai.gen == gen) {
            free(g_ai.output);
            g_ai.output = buf;
            g_ai.output_len = len;
            g_ai.done = 1;
        } else {
            free(buf);
        }
        pthread_mutex_unlock(&g_ai.mu);
    });

    return gen;
}

uint64_t ts_ai_poll(uint64_t gen, uint8_t *out_buf, size_t out_cap, uint8_t *done_out, size_t done_len) {
    uint64_t copied = 0;
    if (done_len >= 1) done_out[0] = 0;
    pthread_mutex_lock(&g_ai.mu);
    if (g_ai.gen != gen) {
        if (done_len >= 1) done_out[0] = 1;
        pthread_mutex_unlock(&g_ai.mu);
        return 0;
    }
    if (done_len >= 1) done_out[0] = (uint8_t)g_ai.done;
    if (g_ai.output && g_ai.output_len > 0 && out_buf && out_cap > 0) {
        copied = g_ai.output_len < out_cap ? g_ai.output_len : out_cap;
        memcpy(out_buf, g_ai.output, copied);
    }
    pthread_mutex_unlock(&g_ai.mu);
    return copied;
}


// ---------- NATIVE MACOS FINDER DRAG-AND-DROP BRIDGE (AppKit NSDraggingDestination) ----------

typedef struct {
    pthread_mutex_t mu;
    int installed;
    int hovering;
    double hover_x;
    double hover_y;
    uint64_t rev;
    double drop_x;
    double drop_y;
    char paths[8192];
} DropHub;

static DropHub g_drop = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .installed = 0,
    .hovering = 0,
    .hover_x = 0.0,
    .hover_y = 0.0,
    .rev = 0,
    .drop_x = 0.0,
    .drop_y = 0.0,
    .paths = {0},
};

static id objc_str(const char *s) {
    Class cls = objc_getClass("NSString");
    return ((id (*)(id, SEL, const char *))objc_msgSend)((id)cls, sel_registerName("stringWithUTF8String:"), s);
}

static void update_drag_pos(id view, id sender, int hovering) {
    CGPoint loc = ((CGPoint (*)(id, SEL))objc_msgSend)(sender, sel_registerName("draggingLocation"));
    CGRect bounds = ((CGRect (*)(id, SEL))objc_msgSend)(view, sel_registerName("bounds"));
    double top_y = (double)bounds.size.height - (double)loc.y;
    pthread_mutex_lock(&g_drop.mu);
    g_drop.hovering = hovering;
    g_drop.hover_x = (double)loc.x;
    g_drop.hover_y = top_y;
    pthread_mutex_unlock(&g_drop.mu);
}

static unsigned long ts_dragging_entered(id self_v, SEL _cmd, id sender) {
    (void)_cmd;
    update_drag_pos(self_v, sender, 1);
    return 1; // NSDragOperationCopy
}

static unsigned long ts_dragging_updated(id self_v, SEL _cmd, id sender) {
    (void)_cmd;
    update_drag_pos(self_v, sender, 1);
    return 1; // NSDragOperationCopy
}

static void ts_dragging_exited(id self_v, SEL _cmd, id sender) {
    (void)self_v; (void)_cmd; (void)sender;
    pthread_mutex_lock(&g_drop.mu);
    g_drop.hovering = 0;
    pthread_mutex_unlock(&g_drop.mu);
}

static BOOL ts_perform_drag(id self_v, SEL _cmd, id sender) {
    (void)_cmd;
    CGPoint loc = ((CGPoint (*)(id, SEL))objc_msgSend)(sender, sel_registerName("draggingLocation"));
    CGRect bounds = ((CGRect (*)(id, SEL))objc_msgSend)(self_v, sel_registerName("bounds"));
    double top_y = (double)bounds.size.height - (double)loc.y;

    id pb = ((id (*)(id, SEL))objc_msgSend)(sender, sel_registerName("draggingPasteboard"));
    id files = ((id (*)(id, SEL, id))objc_msgSend)(pb, sel_registerName("propertyListForType:"), objc_str("NSFilenamesPboardType"));

    char buf[8192];
    size_t len = 0;
    buf[0] = '\0';

    if (files) {
        unsigned long count = ((unsigned long (*)(id, SEL))objc_msgSend)(files, sel_registerName("count"));
        for (unsigned long i = 0; i < count && i < 32; i++) {
            id item = ((id (*)(id, SEL, unsigned long))objc_msgSend)(files, sel_registerName("objectAtIndex:"), i);
            const char *utf8 = ((const char *(*)(id, SEL))objc_msgSend)(item, sel_registerName("UTF8String"));
            if (utf8 && utf8[0] != '\0') {
                size_t sl = strlen(utf8);
                if (len + sl + 2 < sizeof(buf)) {
                    memcpy(buf + len, utf8, sl);
                    len += sl;
                    buf[len++] = '\n';
                }
            }
        }
        buf[len] = '\0';
    }

    pthread_mutex_lock(&g_drop.mu);
    g_drop.hovering = 0;
    if (len > 0) {
        memcpy(g_drop.paths, buf, len + 1);
        g_drop.drop_x = (double)loc.x;
        g_drop.drop_y = top_y;
        g_drop.rev++;
    }
    pthread_mutex_unlock(&g_drop.mu);
    return len > 0 ? 1 : 0;
}

uint64_t ts_drop_install(void) {
    Class nsapp_cls = objc_getClass("NSApplication");
    if (!nsapp_cls) return 0;
    id app = ((id (*)(id, SEL))objc_msgSend)((id)nsapp_cls, sel_registerName("sharedApplication"));
    if (!app) return 0;

    id wins = ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("windows"));
    if (!wins) return 0;
    unsigned long wc = ((unsigned long (*)(id, SEL))objc_msgSend)(wins, sel_registerName("count"));
    if (wc == 0) return 0;

    Class arr_cls = objc_getClass("NSArray");
    id file_type = objc_str("public.file-url");
    id types = ((id (*)(id, SEL, id))objc_msgSend)((id)arr_cls, sel_registerName("arrayWithObject:"), file_type);

    int hooked_any = 0;
    for (unsigned long i = 0; i < wc; i++) {
        id win = ((id (*)(id, SEL, unsigned long))objc_msgSend)(wins, sel_registerName("objectAtIndex:"), i);
        if (!win) continue;
        id view = ((id (*)(id, SEL))objc_msgSend)(win, sel_registerName("contentView"));
        if (!view) continue;
        pthread_mutex_lock(&g_drop.mu);
        if (!g_drop.installed) {
            Class vcls = object_getClass(view);
            class_replaceMethod(vcls, sel_registerName("draggingEntered:"), (IMP)ts_dragging_entered, "Q@:@");
            class_replaceMethod(vcls, sel_registerName("draggingUpdated:"), (IMP)ts_dragging_updated, "Q@:@");
            class_replaceMethod(vcls, sel_registerName("draggingExited:"), (IMP)ts_dragging_exited, "v@:@");
            class_replaceMethod(vcls, sel_registerName("performDragOperation:"), (IMP)ts_perform_drag, "B@:@");
            g_drop.installed = 1;
        }
        pthread_mutex_unlock(&g_drop.mu);
        ((void (*)(id, SEL, id))objc_msgSend)(view, sel_registerName("registerForDraggedTypes:"), types);
        hooked_any = 1;
    }
    return hooked_any ? 1 : 0;
}

// state_out[0] = hovering (0/1), state_out[1] = hover_y_px, state_out[2] = rev, state_out[3] = drop_y_px
uint64_t ts_drop_poll(uint64_t last_rev, uint8_t *out_paths, size_t out_cap, uint64_t *state_out, size_t state_len) {
    uint64_t copied = 0;
    pthread_mutex_lock(&g_drop.mu);
    if (state_len >= 4) {
        state_out[0] = (uint64_t)g_drop.hovering;
        state_out[1] = g_drop.hover_y > 0.0 ? (uint64_t)g_drop.hover_y : 0;
        state_out[2] = g_drop.rev;
        state_out[3] = g_drop.drop_y > 0.0 ? (uint64_t)g_drop.drop_y : 0;
    }
    if (g_drop.rev != last_rev && g_drop.paths[0] != '\0' && out_paths && out_cap > 0) {
        size_t l = strlen(g_drop.paths);
        copied = l < out_cap ? l : out_cap;
        memcpy(out_paths, g_drop.paths, copied);
    }
    pthread_mutex_unlock(&g_drop.mu);
    return copied;
}


// ---------- NATIVE AVPLAYER + 60FPS HARDWARE AVPLAYERLAYER VIDEO BRIDGE ----------

typedef struct {
    pthread_mutex_t mu;
    id player;
    id video_layer;
    int playing;
} MediaHub;

static MediaHub g_media = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .player = NULL,
    .video_layer = NULL,
    .playing = 0,
};

static void remove_video_layer_main(id layer) {
    if (!layer) return;
    ((void (*)(id, SEL))objc_msgSend)(layer, sel_registerName("removeFromSuperlayer"));
    ((void (*)(id, SEL))objc_msgSend)(layer, sel_registerName("release"));
}

static void stop_media_locked(void) {
    if (g_media.video_layer) {
        id old_layer = g_media.video_layer;
        g_media.video_layer = NULL;
        if (pthread_main_np()) {
            remove_video_layer_main(old_layer);
        } else {
            dispatch_async(dispatch_get_main_queue(), ^{
                remove_video_layer_main(old_layer);
            });
        }
    }
    if (g_media.player) {
        ((void (*)(id, SEL))objc_msgSend)(g_media.player, sel_registerName("pause"));
        ((void (*)(id, SEL))objc_msgSend)(g_media.player, sel_registerName("release"));
        g_media.player = NULL;
    }
    g_media.playing = 0;
}

static id attach_video_layer_on_main(id player, double preview_w, double top_y, double thumb_h) {
    Class nsapp_cls = objc_getClass("NSApplication");
    Class pl_cls = objc_getClass("AVPlayerLayer");
    if (!nsapp_cls || !pl_cls || !player) return NULL;
    id app = ((id (*)(id, SEL))objc_msgSend)((id)nsapp_cls, sel_registerName("sharedApplication"));
    if (!app) return NULL;
    id win = ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("keyWindow"));
    if (!win) {
        id wins = ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("windows"));
        if (!wins) return NULL;
        unsigned long wc = ((unsigned long (*)(id, SEL))objc_msgSend)(wins, sel_registerName("count"));
        if (wc == 0) return NULL;
        win = ((id (*)(id, SEL, unsigned long))objc_msgSend)(wins, sel_registerName("objectAtIndex:"), 0);
    }
    if (!win) return NULL;
    id view = ((id (*)(id, SEL))objc_msgSend)(win, sel_registerName("contentView"));
    if (!view) return NULL;

    ((void (*)(id, SEL, BOOL))objc_msgSend)(view, sel_registerName("setWantsLayer:"), 1);
    id root_layer = ((id (*)(id, SEL))objc_msgSend)(view, sel_registerName("layer"));
    if (!root_layer) return NULL;

    CGRect bounds = ((CGRect (*)(id, SEL))objc_msgSend)(view, sel_registerName("bounds"));
    double w = preview_w - 46.0;
    if (w < 120.0) w = 120.0;
    double x = (double)bounds.size.width - preview_w + 23.0;
    if (x < 0.0) x = 0.0;
    double h = (thumb_h > 40.0) ? thumb_h : 210.0;
    BOOL flipped = ((BOOL (*)(id, SEL))objc_msgSend)(root_layer, sel_registerName("isGeometryFlipped"));
    double ly = flipped ? top_y : ((double)bounds.size.height - top_y - h);
    if (ly < 0.0) ly = 0.0;

    id layer = ((id (*)(id, SEL, id))objc_msgSend)((id)pl_cls, sel_registerName("playerLayerWithPlayer:"), player);
    if (!layer) return NULL;
    ((id (*)(id, SEL))objc_msgSend)(layer, sel_registerName("retain"));
    ((void (*)(id, SEL, CGRect))objc_msgSend)(layer, sel_registerName("setFrame:"), CGRectMake(x, ly, w, h));
    ((void (*)(id, SEL, id))objc_msgSend)(layer, sel_registerName("setVideoGravity:"), objc_str("AVLayerVideoGravityResizeAspect"));
    ((void (*)(id, SEL, double))objc_msgSend)(layer, sel_registerName("setCornerRadius:"), 6.0);
    ((void (*)(id, SEL, BOOL))objc_msgSend)(layer, sel_registerName("setMasksToBounds:"), 1);
    ((void (*)(id, SEL, double))objc_msgSend)(layer, sel_registerName("setZPosition:"), 50.0);
    CGColorRef blk = CGColorCreateGenericRGB(0.05, 0.05, 0.06, 1.0);
    if (blk) {
        ((void (*)(id, SEL, CGColorRef))objc_msgSend)(layer, sel_registerName("setBackgroundColor:"), blk);
        CGColorRelease(blk);
    }
    ((void (*)(id, SEL, id))objc_msgSend)(root_layer, sel_registerName("addSublayer:"), layer);
    return layer;
}

uint64_t ts_media_play(const uint8_t *path_ptr, size_t path_len, uint32_t start_sec, uint8_t show_video, double preview_w, double top_y, double thumb_h) {
    if (!path_ptr || path_len == 0) return 0;
    char path[2048];
    size_t plen = path_len < sizeof(path) - 1 ? path_len : sizeof(path) - 1;
    memcpy(path, path_ptr, plen);
    path[plen] = '\0';

    Class nsstr_cls = objc_getClass("NSString");
    Class nsurl_cls = objc_getClass("NSURL");
    Class player_cls = objc_getClass("AVPlayer");
    if (!nsstr_cls || !nsurl_cls || !player_cls) return 0;

    id pstr = ((id (*)(id, SEL, const char *))objc_msgSend)((id)nsstr_cls, sel_registerName("stringWithUTF8String:"), path);
    if (!pstr) return 0;
    id url = ((id (*)(id, SEL, id))objc_msgSend)((id)nsurl_cls, sel_registerName("fileURLWithPath:"), pstr);
    if (!url) return 0;

    id alloc_p = ((id (*)(id, SEL))objc_msgSend)((id)player_cls, sel_registerName("alloc"));
    id player = ((id (*)(id, SEL, id))objc_msgSend)(alloc_p, sel_registerName("initWithURL:"), url);
    if (!player) return 0;

    if (start_sec > 0) {
        CMTime target = CMTimeMakeWithSeconds((double)start_sec, 600);
        ((void (*)(id, SEL, CMTime, CMTime, CMTime))objc_msgSend)(
            player,
            sel_registerName("seekToTime:toleranceBefore:toleranceAfter:"),
            target,
            kCMTimeZero,
            kCMTimeZero
        );
    }

    pthread_mutex_lock(&g_media.mu);
    stop_media_locked();
    g_media.player = player;
    g_media.playing = 1;
    if (show_video) {
        g_media.video_layer = attach_video_layer_on_main(player, preview_w, top_y, thumb_h);
    }
    pthread_mutex_unlock(&g_media.mu);

    ((void (*)(id, SEL))objc_msgSend)(player, sel_registerName("play"));
    return 1;
}

void ts_media_set_visible(uint8_t visible) {
    pthread_mutex_lock(&g_media.mu);
    id layer = g_media.video_layer;
    pthread_mutex_unlock(&g_media.mu);
    if (layer) {
        ((void (*)(id, SEL, BOOL))objc_msgSend)(layer, sel_registerName("setHidden:"), visible ? 0 : 1);
    }
}

void ts_media_stop(void) {
    pthread_mutex_lock(&g_media.mu);
    stop_media_locked();
    pthread_mutex_unlock(&g_media.mu);
}

// status_out[0] = playing (0/1), status_out[1] = current_ms
void ts_media_pos_ms(uint64_t *status_out, size_t status_len) {
    if (status_len < 2) return;
    status_out[0] = 0;
    status_out[1] = 0;
    pthread_mutex_lock(&g_media.mu);
    if (g_media.player && g_media.playing) {
        float rate = ((float (*)(id, SEL))objc_msgSend)(g_media.player, sel_registerName("rate"));
        CMTime cur = ((CMTime (*)(id, SEL))objc_msgSend)(g_media.player, sel_registerName("currentTime"));
        double secs = CMTimeGetSeconds(cur);
        if (secs < 0.0 || secs != secs) secs = 0.0;
        status_out[0] = (rate > 0.01f) ? 1 : 0;
        status_out[1] = (uint64_t)(secs * 1000.0);
        if (rate <= 0.01f && secs > 0.2) {
            g_media.playing = 0;
        }
    }
    pthread_mutex_unlock(&g_media.mu);
}


// ---------- NATIVE MACOS TOP MENU BAR (File / Search / View with HoudahSpot shortcuts) ----------

typedef struct {
    pthread_mutex_t mu;
    int installed;
    uint64_t rev;
    uint32_t last_cmd;
    id target;
} MenuHub;

static MenuHub g_menu = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .installed = 0,
    .rev = 0,
    .last_cmd = 0,
    .target = NULL,
};

void ts_menu_set_window_origin(double x, double y) {
    dispatch_async(dispatch_get_main_queue(), ^{
        Class app_cls = objc_getClass("NSApplication");
        if (!app_cls) return;
        id app = ((id (*)(id, SEL))objc_msgSend)((id)app_cls, sel_registerName("sharedApplication"));
        if (!app) return;
        id wins = ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("windows"));
        if (!wins) return;
        unsigned long wc = ((unsigned long (*)(id, SEL))objc_msgSend)(wins, sel_registerName("count"));
        if (wc == 0) return;
        id win = ((id (*)(id, SEL, unsigned long))objc_msgSend)(wins, sel_registerName("objectAtIndex:"), 0);
        if (!win) return;
        CGPoint pt = {x, y};
        ((void (*)(id, SEL, CGPoint))objc_msgSend)(win, sel_registerName("setFrameOrigin:"), pt);
    });
}

static void ts_open_new_window_async(void) {
    double nx = -1.0;
    double ny = -1.0;
    Class app_cls = objc_getClass("NSApplication");
    if (app_cls) {
        id app = ((id (*)(id, SEL))objc_msgSend)((id)app_cls, sel_registerName("sharedApplication"));
        id win = app ? ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("keyWindow")) : NULL;
        if (!win && app) {
            id wins = ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("windows"));
            if (wins && ((unsigned long (*)(id, SEL))objc_msgSend)(wins, sel_registerName("count")) > 0) {
                win = ((id (*)(id, SEL, unsigned long))objc_msgSend)(wins, sel_registerName("objectAtIndex:"), 0);
            }
        }
        if (win) {
            CGRect f = ((CGRect (*)(id, SEL))objc_msgSend)(win, sel_registerName("frame"));
            nx = (double)f.origin.x - 28.0;
            ny = (double)f.origin.y - 28.0;
            if (nx < 16.0) nx = 16.0;
            if (ny < 40.0) ny = 40.0;
        }
    }
    dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
        char cmd[512];
        if (nx >= 0.0 && ny >= 0.0) {
            snprintf(cmd, sizeof(cmd), "'/Applications/Torpedo Search.app/Contents/MacOS/Torpedo Search' --child-window --pos %.0f %.0f >/dev/null 2>&1 &", nx, ny);
        } else {
            snprintf(cmd, sizeof(cmd), "'/Applications/Torpedo Search.app/Contents/MacOS/Torpedo Search' --child-window >/dev/null 2>&1 &");
        }
        (void)system(cmd);
    });
}

void ts_menu_open_new_window(void) {
    ts_open_new_window_async();
}

static void wake_run_loop(void) {
    Class ev_cls = objc_getClass("NSEvent");
    Class app_cls = objc_getClass("NSApplication");
    if (!ev_cls || !app_cls) return;
    id app = ((id (*)(id, SEL))objc_msgSend)((id)app_cls, sel_registerName("sharedApplication"));
    if (!app) return;
    // NSEventTypeApplicationDefined = 15
    CGPoint zero = {0.0, 0.0};
    id ev = ((id (*)(id, SEL, unsigned long, CGPoint, unsigned long, double, long, id, short, long, long))objc_msgSend)(
        (id)ev_cls,
        sel_registerName("otherEventWithType:location:modifierFlags:timestamp:windowNumber:context:subtype:data1:data2:"),
        15UL, zero, 0UL, 0.0, 0L, NULL, (short)0, 0L, 0L
    );
    if (ev) {
        ((void (*)(id, SEL, id, BOOL))objc_msgSend)(app, sel_registerName("postEvent:atStart:"), ev, 0);
    }
}

static void ts_menu_action(id self_o, SEL _cmd, id sender) {
    (void)self_o; (void)_cmd;
    long tag = ((long (*)(id, SEL))objc_msgSend)(sender, sel_registerName("tag"));
    if (tag == 101) {
        ts_open_new_window_async();
        return;
    }
    if (tag > 0) {
        pthread_mutex_lock(&g_menu.mu);
        g_menu.last_cmd = (uint32_t)tag;
        g_menu.rev++;
        pthread_mutex_unlock(&g_menu.mu);
        wake_run_loop();
    }
}

static void add_menu_item(id menu, id target, const char *title, const char *key_eq, unsigned long mods, long tag) {
    Class mi_cls = objc_getClass("NSMenuItem");
    id alloc_mi = ((id (*)(id, SEL))objc_msgSend)((id)mi_cls, sel_registerName("alloc"));
    id item = ((id (*)(id, SEL, id, SEL, id))objc_msgSend)(
        alloc_mi,
        sel_registerName("initWithTitle:action:keyEquivalent:"),
        objc_str(title),
        sel_registerName("tsMenuAction:"),
        objc_str(key_eq)
    );
    ((void (*)(id, SEL, id))objc_msgSend)(item, sel_registerName("setTarget:"), target);
    ((void (*)(id, SEL, long))objc_msgSend)(item, sel_registerName("setTag:"), tag);
    if (mods != 0) {
        ((void (*)(id, SEL, unsigned long))objc_msgSend)(item, sel_registerName("setKeyEquivalentModifierMask:"), mods);
    }
    ((void (*)(id, SEL, id))objc_msgSend)(menu, sel_registerName("addItem:"), item);
}

static void add_menu_sep(id menu) {
    Class mi_cls = objc_getClass("NSMenuItem");
    id sep = ((id (*)(id, SEL))objc_msgSend)((id)mi_cls, sel_registerName("separatorItem"));
    ((void (*)(id, SEL, id))objc_msgSend)(menu, sel_registerName("addItem:"), sep);
}

static id make_submenu(const char *title) {
    Class menu_cls = objc_getClass("NSMenu");
    id alloc_m = ((id (*)(id, SEL))objc_msgSend)((id)menu_cls, sel_registerName("alloc"));
    return ((id (*)(id, SEL, id))objc_msgSend)(alloc_m, sel_registerName("initWithTitle:"), objc_str(title));
}

static void insert_top_menu(id main_menu, id submenu, const char *title, long index) {
    Class mi_cls = objc_getClass("NSMenuItem");
    id alloc_mi = ((id (*)(id, SEL))objc_msgSend)((id)mi_cls, sel_registerName("alloc"));
    id top = ((id (*)(id, SEL, id, SEL, id))objc_msgSend)(
        alloc_mi,
        sel_registerName("initWithTitle:action:keyEquivalent:"),
        objc_str(title),
        NULL,
        objc_str("")
    );
    ((void (*)(id, SEL, id))objc_msgSend)(top, sel_registerName("setSubmenu:"), submenu);
    unsigned long count = ((unsigned long (*)(id, SEL))objc_msgSend)(main_menu, sel_registerName("numberOfItems"));
    long pos = (index >= 0 && (unsigned long)index <= count) ? index : (long)count;
    ((void (*)(id, SEL, id, long))objc_msgSend)(main_menu, sel_registerName("insertItem:atIndex:"), top, pos);
}

uint64_t ts_menu_install(void) {
    pthread_mutex_lock(&g_menu.mu);
    if (g_menu.installed) {
        pthread_mutex_unlock(&g_menu.mu);
        return 1;
    }
    pthread_mutex_unlock(&g_menu.mu);

    Class nsapp_cls = objc_getClass("NSApplication");
    if (!nsapp_cls) return 0;
    id app = ((id (*)(id, SEL))objc_msgSend)((id)nsapp_cls, sel_registerName("sharedApplication"));
    if (!app) return 0;
    id main_menu = ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("mainMenu"));
    if (!main_menu) return 0;

    // Create a lightweight ObjC target class for menu actions
    Class nsobj = objc_getClass("NSObject");
    Class tcls = objc_getClass("TSMenuTarget");
    if (!tcls) {
        tcls = objc_allocateClassPair(nsobj, "TSMenuTarget", 0);
        if (tcls) {
            class_addMethod(tcls, sel_registerName("tsMenuAction:"), (IMP)ts_menu_action, "v@:@");
            objc_registerClassPair(tcls);
        }
    }
    if (!tcls) return 0;
    id target = ((id (*)(id, SEL))objc_msgSend)((id)tcls, sel_registerName("new"));

    // NSEventModifierFlags
    const unsigned long MOD_CMD   = (1UL << 20);
    const unsigned long MOD_SHIFT = (1UL << 17);
    const unsigned long MOD_OPT   = (1UL << 19);
    const unsigned long MOD_CTRL  = (1UL << 18);

    // File menu (index 1, right after Torpedo Search)
    id file_m = make_submenu("File");
    add_menu_item(file_m, target, "New Search Window", "n", MOD_CMD, 101);
    add_menu_item(file_m, target, "New Search Tab", "t", MOD_CMD, 102);
    add_menu_item(file_m, target, "Clone Search Tab", "T", MOD_CMD | MOD_SHIFT, 103);
    add_menu_item(file_m, target, "Close Tab", "w", MOD_CMD, 104);
    add_menu_sep(file_m);
    add_menu_item(file_m, target, "Save As Template...", "s", MOD_CMD | MOD_CTRL, 105);
    add_menu_item(file_m, target, "Reset Search", "N", MOD_CMD | MOD_SHIFT, 106);
    insert_top_menu(main_menu, file_m, "File", 1);

    // Ensure standard Edit menu exists so Cmd+A/C/X/V/Z work natively in all text fields.
    int has_edit = 0;
    unsigned long ec_cnt = ((unsigned long (*)(id, SEL))objc_msgSend)(main_menu, sel_registerName("numberOfItems"));
    for (unsigned long ei = 0; ei < ec_cnt; ei++) {
        id it = ((id (*)(id, SEL, long))objc_msgSend)(main_menu, sel_registerName("itemAtIndex:"), (long)ei);
        id sub = it ? ((id (*)(id, SEL))objc_msgSend)(it, sel_registerName("submenu")) : NULL;
        id title_s = sub ? ((id (*)(id, SEL))objc_msgSend)(sub, sel_registerName("title")) : NULL;
        const char *utf8 = title_s ? ((const char *(*)(id, SEL))objc_msgSend)(title_s, sel_registerName("UTF8String")) : NULL;
        if (utf8 && strcmp(utf8, "Edit") == 0) { has_edit = 1; break; }
    }
    if (!has_edit) {
        id edit_m = make_submenu("Edit");
        Class mi_cls = objc_getClass("NSMenuItem");
        struct { const char *title; const char *sel; const char *key; unsigned long mods; } edit_items[] = {
            {"Undo", "undo:", "z", MOD_CMD},
            {"Redo", "redo:", "Z", MOD_CMD | MOD_SHIFT},
            {"Cut", "cut:", "x", MOD_CMD},
            {"Copy", "copy:", "c", MOD_CMD},
            {"Paste", "paste:", "v", MOD_CMD},
            {"Select All", "selectAll:", "a", MOD_CMD},
        };
        for (int k = 0; k < 6; k++) {
            if (k == 2) add_menu_sep(edit_m);
            id alloc_mi = ((id (*)(id, SEL))objc_msgSend)((id)mi_cls, sel_registerName("alloc"));
            id mi = ((id (*)(id, SEL, id, SEL, id))objc_msgSend)(
                alloc_mi,
                sel_registerName("initWithTitle:action:keyEquivalent:"),
                objc_str(edit_items[k].title),
                sel_registerName(edit_items[k].sel),
                objc_str(edit_items[k].key)
            );
            ((void (*)(id, SEL, unsigned long))objc_msgSend)(mi, sel_registerName("setKeyEquivalentModifierMask:"), edit_items[k].mods);
            ((void (*)(id, SEL, id))objc_msgSend)(edit_m, sel_registerName("addItem:"), mi);
        }
        insert_top_menu(main_menu, edit_m, "Edit", 2);
    }

    // Search menu (index 3, right after Edit)
    id search_m = make_submenu("Search");
    add_menu_item(search_m, target, "Run Search", "\r", MOD_CMD, 201);
    add_menu_item(search_m, target, "AI Search...", "j", MOD_CMD, 202);
    add_menu_item(search_m, target, "Command Palette...", "k", MOD_CMD, 203);
    add_menu_sep(search_m);
    add_menu_item(search_m, target, "Add Rule", "r", MOD_CMD | MOD_OPT, 204);
    add_menu_item(search_m, target, "Add OR Group", "g", MOD_CMD | MOD_OPT, 205);
    add_menu_sep(search_m);
    add_menu_item(search_m, target, "Add Search Folder...", "l", MOD_CMD | MOD_OPT, 206);
    add_menu_item(search_m, target, "Add Exclude Folder...", "e", MOD_CMD | MOD_OPT, 207);
    add_menu_item(search_m, target, "Filter Results...", "f", MOD_CMD | MOD_SHIFT, 208);
    add_menu_sep(search_m);
    add_menu_item(search_m, target, "Previous Search", "[", MOD_CMD, 209);
    add_menu_item(search_m, target, "Next Search", "]", MOD_CMD, 210);
    insert_top_menu(main_menu, search_m, "Search", 3);

    // Append HoudahSpot items to existing View menu (scan all items so we never create a duplicate View menu)
    id view_m = NULL;
    unsigned long mcount = ((unsigned long (*)(id, SEL))objc_msgSend)(main_menu, sel_registerName("numberOfItems"));
    for (unsigned long mi = 0; mi < mcount; mi++) {
        id it = ((id (*)(id, SEL, long))objc_msgSend)(main_menu, sel_registerName("itemAtIndex:"), (long)mi);
        id sub = it ? ((id (*)(id, SEL))objc_msgSend)(it, sel_registerName("submenu")) : NULL;
        id title_s = sub ? ((id (*)(id, SEL))objc_msgSend)(sub, sel_registerName("title")) : NULL;
        const char *utf8 = title_s ? ((const char *(*)(id, SEL))objc_msgSend)(title_s, sel_registerName("UTF8String")) : NULL;
        if (utf8 && strcmp(utf8, "View") == 0) {
            view_m = sub;
            break;
        }
    }
    if (!view_m) {
        view_m = make_submenu("View");
        insert_top_menu(main_menu, view_m, "View", 4);
    } else {
        add_menu_sep(view_m);
    }
    add_menu_item(view_m, target, "as Grid", "1", MOD_CMD, 301);
    add_menu_item(view_m, target, "as List", "2", MOD_CMD, 302);
    add_menu_sep(view_m);
    add_menu_item(view_m, target, "Toggle Left / Top Filters", "f", MOD_CMD | MOD_OPT, 303);
    add_menu_item(view_m, target, "Toggle Preview Pane", "p", MOD_CMD | MOD_OPT, 304);
    add_menu_item(view_m, target, "Toggle Dark Mode", "d", MOD_CMD | MOD_SHIFT, 305);
    add_menu_sep(view_m);
    add_menu_item(view_m, target, "Previous Tab", "[", MOD_CMD | MOD_SHIFT, 306);
    add_menu_item(view_m, target, "Next Tab", "]", MOD_CMD | MOD_SHIFT, 307);

    pthread_mutex_lock(&g_menu.mu);
    g_menu.target = target;
    g_menu.installed = 1;
    pthread_mutex_unlock(&g_menu.mu);
    return 1;
}

uint32_t ts_menu_poll(uint64_t *rev_inout) {
    uint32_t cmd = 0;
    pthread_mutex_lock(&g_menu.mu);
    if (rev_inout && g_menu.rev != rev_inout[0]) {
        rev_inout[0] = g_menu.rev;
        cmd = g_menu.last_cmd;
    }
    pthread_mutex_unlock(&g_menu.mu);
    return cmd;
}

// ---------- ZERO-DEAD-END NATIVE FILESYSTEM SCAN FALLBACK ----------

typedef struct {
    char **excludes;
    size_t exclude_count;
    const char *needle;
    const char *ext;
    size_t max_count;
    size_t found;
    uint64_t gen;
    struct timespec deadline;
    char *out;
    size_t len;
    size_t cap;
} FsScanCtx;

static int fs_past_deadline(const struct timespec *dl) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec > dl->tv_sec) || (now.tv_sec == dl->tv_sec && now.tv_nsec >= dl->tv_nsec);
}

static int fs_is_excluded(const FsScanCtx *ctx, const char *path, const char *name) {
    if (name[0] == '.' && (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strcmp(name, ".git") == 0 || strcmp(name, ".Trash") == 0)) {
        return 1;
    }
    if (strcmp(name, "node_modules") == 0 || strcmp(name, ".Spotlight-V100") == 0) {
        return 1;
    }
    for (size_t i = 0; i < ctx->exclude_count; i++) {
        const char *ex = ctx->excludes[i];
        size_t el = strlen(ex);
        if (el == 0) continue;
        if (strncmp(path, ex, el) == 0 && (path[el] == '\0' || path[el] == '/')) {
            return 1;
        }
    }
    return 0;
}

static int fs_ext_matches(const char *name, const char *ext) {
    if (!ext || ext[0] == '\0') return 1;
    const char *dot = strrchr(name, '.');
    if (!dot || dot[1] == '\0') return 0;
    return strcasecmp(dot + 1, ext) == 0;
}

static void fs_walk(FsScanCtx *ctx, const char *dir_path, int depth) {
    if (depth > 7 || ctx->found >= ctx->max_count || fs_past_deadline(&ctx->deadline)) return;
    pthread_mutex_lock(&g_hub.mu);
    int cancelled = (g_hub.active_gen != ctx->gen);
    pthread_mutex_unlock(&g_hub.mu);
    if (cancelled) return;

    DIR *d = opendir(dir_path);
    if (!d) return;

    struct dirent *ent;
    char child[2048];
    while ((ent = readdir(d)) != NULL) {
        if (ctx->found >= ctx->max_count || fs_past_deadline(&ctx->deadline)) break;
        const char *name = ent->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;

        size_t dl = strlen(dir_path);
        if (dl > 1 && dir_path[dl - 1] == '/') {
            snprintf(child, sizeof(child), "%s%s", dir_path, name);
        } else {
            snprintf(child, sizeof(child), "%s/%s", dir_path, name);
        }
        if (fs_is_excluded(ctx, child, name)) continue;

        struct stat st;
        if (lstat(child, &st) != 0) continue;
        int is_dir = S_ISDIR(st.st_mode);
        int is_reg = S_ISREG(st.st_mode);

        int name_ok = (!ctx->needle || ctx->needle[0] == '\0' || strcasestr(name, ctx->needle) != NULL);
        int ext_ok = fs_ext_matches(name, ctx->ext);
        if (name_ok && ext_ok && (is_reg || is_dir)) {
            char mod_s[48], cre_s[48];
            format_epoch((time_t)st.st_mtimespec.tv_sec, mod_s, sizeof(mod_s));
            format_epoch((time_t)st.st_birthtimespec.tv_sec, cre_s, sizeof(cre_s));
            const char *kind = is_dir ? "Folder" : "Document";
            long long sz = is_reg ? (long long)st.st_size : 0;

            char meta[512];
            snprintf(meta, sizeof(meta),
                "\t%s\t%lld\t%lld\t%s\t%lld\t%s\t0\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\n",
                kind, sz, (long long)st.st_mtimespec.tv_sec, mod_s,
                (long long)st.st_birthtimespec.tv_sec, cre_s);

            append_str_sanitized(&ctx->out, &ctx->len, &ctx->cap, child);
            size_t mlen = strlen(meta);
            if (ctx->len + mlen + 2 >= ctx->cap) {
                ctx->cap = (ctx->cap + mlen + 2048) * 2;
                char *nx = (char *)realloc(ctx->out, ctx->cap);
                if (!nx) break;
                ctx->out = nx;
            }
            memcpy(ctx->out + ctx->len, meta, mlen);
            ctx->len += mlen;
            ctx->out[ctx->len] = '\0';
            ctx->found++;
        }

        if (is_dir && !S_ISLNK(st.st_mode)) {
            // Skip .app / .framework bundles during deep scan
            size_t nl = strlen(name);
            int is_bundle = (nl > 4 && strcmp(name + nl - 4, ".app") == 0) ||
                            (nl > 10 && strcmp(name + nl - 10, ".framework") == 0);
            if (!is_bundle) {
                fs_walk(ctx, child, depth + 1);
            }
        }
    }
    closedir(d);
}

uint64_t ts_fs_scan_start(
    const uint8_t *scopes_ptr, size_t scopes_len,
    const uint8_t *excludes_ptr, size_t excludes_len,
    const uint8_t *needle_ptr, size_t needle_len,
    const uint8_t *ext_ptr, size_t ext_len,
    uint64_t max_count
) {
    ensure_queue();

    char *scopy = (char *)calloc(1, scopes_len + 1);
    char *ecopy = (char *)calloc(1, excludes_len + 1);
    char *ncopy = (char *)calloc(1, needle_len + 1);
    char *xcopy = (char *)calloc(1, ext_len + 1);
    if (scopy && scopes_len > 0) memcpy(scopy, scopes_ptr, scopes_len);
    if (ecopy && excludes_len > 0) memcpy(ecopy, excludes_ptr, excludes_len);
    if (ncopy && needle_len > 0) memcpy(ncopy, needle_ptr, needle_len);
    if (xcopy && ext_len > 0) memcpy(xcopy, ext_ptr, ext_len);

    pthread_mutex_lock(&g_hub.mu);
    stop_active_locked();
    uint64_t gen = ++g_hub.active_gen;
    g_hub.done = 0;
    g_hub.failed = 0;
    free(g_hub.buf);
    g_hub.buf = NULL;
    g_hub.buf_len = 0;
    g_hub.data_rev++;
    pthread_mutex_unlock(&g_hub.mu);

    dispatch_async(g_hub.queue, ^{
        FsScanCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.needle = ncopy ? ncopy : "";
        ctx.ext = xcopy ? xcopy : "";
        ctx.max_count = (max_count > 0 && max_count <= 500) ? (size_t)max_count : 250;
        ctx.gen = gen;
        ctx.cap = 16384;
        ctx.out = (char *)malloc(ctx.cap);
        if (ctx.out) ctx.out[0] = '\0';

        clock_gettime(CLOCK_MONOTONIC, &ctx.deadline);
        ctx.deadline.tv_sec += 2;
        ctx.deadline.tv_nsec += 500000000L;
        if (ctx.deadline.tv_nsec >= 1000000000L) {
            ctx.deadline.tv_sec += 1;
            ctx.deadline.tv_nsec -= 1000000000L;
        }

        // Parse newline-separated excludes
        char *ex_arr[64];
        size_t ex_cnt = 0;
        if (ecopy && ecopy[0] != '\0') {
            char *sp = NULL;
            char *tok = strtok_r(ecopy, "\n", &sp);
            while (tok && ex_cnt < 64) {
                if (tok[0] != '\0') ex_arr[ex_cnt++] = tok;
                tok = strtok_r(NULL, "\n", &sp);
            }
        }
        ctx.excludes = ex_arr;
        ctx.exclude_count = ex_cnt;

        if (scopy && scopy[0] != '\0' && ctx.out) {
            char *sp = NULL;
            char *tok = strtok_r(scopy, "\n", &sp);
            while (tok && ctx.found < ctx.max_count) {
                if (tok[0] != '\0') {
                    fs_walk(&ctx, tok, 0);
                }
                tok = strtok_r(NULL, "\n", &sp);
            }
        }

        pthread_mutex_lock(&g_hub.mu);
        if (g_hub.active_gen == gen) {
            free(g_hub.buf);
            g_hub.buf = ctx.out;
            g_hub.buf_len = ctx.len;
            g_hub.data_rev++;
            g_hub.done = 1;
        } else {
            free(ctx.out);
        }
        pthread_mutex_unlock(&g_hub.mu);

        free(scopy);
        free(ecopy);
        free(ncopy);
        free(xcopy);
    });

    return gen;
}

// ---------- NATIVE FILE DRAG-OUT (to Finder, Slack, Mail, T3 Code) ----------

static unsigned long ts_drag_source_ops(id self, SEL _cmd, id session, long context) {
    (void)self; (void)_cmd; (void)session; (void)context;
    return 1UL; // NSDragOperationCopy
}

uint64_t ts_drag_files_start(const uint8_t *paths_ptr, size_t paths_len) {
    if (!paths_ptr || paths_len == 0) return 0;
    char *pcopy = (char *)malloc(paths_len + 1);
    if (!pcopy) return 0;
    memcpy(pcopy, paths_ptr, paths_len);
    pcopy[paths_len] = '\0';

    dispatch_async(dispatch_get_main_queue(), ^{
        Class nsapp_cls = objc_getClass("NSApplication");
        id app = nsapp_cls ? ((id (*)(id, SEL))objc_msgSend)((id)nsapp_cls, sel_registerName("sharedApplication")) : NULL;
        id win = app ? ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("keyWindow")) : NULL;
        id view = win ? ((id (*)(id, SEL))objc_msgSend)(win, sel_registerName("contentView")) : NULL;
        id ev = app ? ((id (*)(id, SEL))objc_msgSend)(app, sel_registerName("currentEvent")) : NULL;
        if (!view || !ev) {
            free(pcopy);
            return;
        }

        Class arr_cls = objc_getClass("NSMutableArray");
        Class url_cls = objc_getClass("NSURL");
        Class di_cls = objc_getClass("NSDraggingItem");
        Class ws_cls = objc_getClass("NSWorkspace");
        id items = ((id (*)(id, SEL))objc_msgSend)((id)arr_cls, sel_registerName("array"));
        id ws = ws_cls ? ((id (*)(id, SEL))objc_msgSend)((id)ws_cls, sel_registerName("sharedWorkspace")) : NULL;

        // Current mouse location in view coordinates
        CGPoint loc = ((CGPoint (*)(id, SEL))objc_msgSend)(ev, sel_registerName("locationInWindow"));

        char *sp = NULL;
        char *tok = strtok_r(pcopy, "\n", &sp);
        int idx = 0;
        while (tok && idx < 32) {
            if (tok[0] != '\0') {
                id ns_path = objc_str(tok);
                id url = ((id (*)(id, SEL, id))objc_msgSend)((id)url_cls, sel_registerName("fileURLWithPath:"), ns_path);
                if (url) {
                    id alloc_di = ((id (*)(id, SEL))objc_msgSend)((id)di_cls, sel_registerName("alloc"));
                    id di = ((id (*)(id, SEL, id))objc_msgSend)(alloc_di, sel_registerName("initWithPasteboardWriter:"), url);
                    if (di) {
                        id icon = ws ? ((id (*)(id, SEL, id))objc_msgSend)(ws, sel_registerName("iconForFile:"), ns_path) : NULL;
                        CGRect frame = CGRectMake(loc.x - 16.0 + (CGFloat)(idx * 4), loc.y - 16.0 - (CGFloat)(idx * 4), 36.0, 36.0);
                        ((void (*)(id, SEL, CGRect, id))objc_msgSend)(di, sel_registerName("setDraggingFrame:contents:"), frame, icon);
                        ((void (*)(id, SEL, id))objc_msgSend)(items, sel_registerName("addObject:"), di);
                        idx++;
                    }
                }
            }
            tok = strtok_r(NULL, "\n", &sp);
        }
        free(pcopy);

        if (idx == 0) return;

        Class nsobj = objc_getClass("NSObject");
        Class dcls = objc_getClass("TSDragSource");
        if (!dcls) {
            dcls = objc_allocateClassPair(nsobj, "TSDragSource", 0);
            if (dcls) {
                class_addMethod(dcls, sel_registerName("draggingSession:sourceOperationMaskForDraggingContext:"), (IMP)ts_drag_source_ops, "Q@:@q");
                objc_registerClassPair(dcls);
            }
        }
        if (!dcls) return;
        static id g_drag_src = NULL;
        if (!g_drag_src) {
            g_drag_src = ((id (*)(id, SEL))objc_msgSend)((id)dcls, sel_registerName("new"));
        }
        ((id (*)(id, SEL, id, id, id))objc_msgSend)(
            view,
            sel_registerName("beginDraggingSessionWithItems:event:source:"),
            items,
            ev,
            g_drag_src
        );
    });
    return 1;
}
