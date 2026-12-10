/*
 * CarPlay Mixable Siri Audio Hook Module
 *
 * Implements:
 *   1. Zero-impact control-SETUP probe logging whether the phone proposes
 *      "enhancedSiri" in request["features"].
 *   2. Opt-in /info advertisement of enhancedSiriInfo with
 *      enhancedSiriVoice=false, enhancedSiriNotMixable=false (which sets
 *      SupportsMixableSiriAudio=true on iOS), and an empty
 *      voiceModelSupportedLanguages array, plus
 * extendedFeatures+="enhancedSiri".
 *   3. Opt-in control-SETUP negotiation adding "enhancedSiri" to
 *      response["enabledFeatures"] strictly when the phone proposed it.
 *   4. Safe HTTP 200 acknowledgement and WARN logging for incoming 'zll ' /
 *      enhancedSiriParameters messages on the control stream so stock 210.81
 *      does not 404/teardown the session.
 *
 * See docs/altscreen-and-video/SIRI_MIXABLE_AUDIO.md and
 * docs/altscreen-and-video/ENHANCED_SIRI_CONTRACT.md.
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#include "siri_mixable_hook.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>

#ifdef __QNXNTO__
#include <dlfcn.h>
#include <sys/asoundlib.h>
#endif

#if HOOK_WIRELESS
#include "../wireless/audio_codec.h"
#include "../wireless/pairing.h"
#include "../wireless/stock210_abi.h"
extern int cp_media_aux_claim(void *session, int type, uint8_t key[32]);
#ifdef __QNXNTO__
#include <opus.h>
#endif
#endif

#define LOG_MODULE "siri_mix"
#define SIRI_CFENC_UTF8 0x08000100U
#define SIRI_ENHANCED_TOKEN "enhancedSiri"
#define SIRI_ZLL_PLIST_MARKER "enhancedSiriParameters"

/* ── Pure helpers (host-testable without CF/QNX) ─────────────────────────── */

siri_mixable_mode_t siri_mixable_parse_mode(const char *value) {
  if (!value || !*value)
    return SIRI_MIXABLE_MODE_PROBE;
  if (!strcmp(value, "1") || !strcasecmp(value, "true") ||
      !strcasecmp(value, "yes") || !strcasecmp(value, "on")) {
    return SIRI_MIXABLE_MODE_NEGOTIATE;
  }
  if (!strcasecmp(value, "info")) {
    return SIRI_MIXABLE_MODE_INFO_ONLY;
  }
  return SIRI_MIXABLE_MODE_PROBE;
}

#ifndef SIRI_MIXABLE_DEFAULT_ENV
#define SIRI_MIXABLE_DEFAULT_ENV "1"
#endif

static siri_mixable_mode_t siri_mixable_current_mode(void) {
  const char *v = getenv("CARPLAY_SIRI_MIXABLE");
  return siri_mixable_parse_mode((v && *v) ? v : SIRI_MIXABLE_DEFAULT_ENV);
}

static int mem_contains_ascii(const uint8_t *buf, size_t len,
                              const char *needle) {
  size_t nlen;
  size_t i;

  if (!buf || !needle)
    return 0;
  nlen = strlen(needle);
  if (nlen == 0 || len < nlen)
    return 0;
  for (i = 0; i + nlen <= len; ++i) {
    if (memcmp(buf + i, needle, nlen) == 0)
      return 1;
  }
  return 0;
}

static int path_contains_ci(const char *path, size_t path_len,
                            const char *needle) {
  size_t nlen;
  size_t i, j;

  if (!path || !needle)
    return 0;
  nlen = strlen(needle);
  if (nlen == 0 || path_len < nlen)
    return 0;
  for (i = 0; i + nlen <= path_len; ++i) {
    for (j = 0; j < nlen; ++j) {
      if (tolower((unsigned char)path[i + j]) !=
          tolower((unsigned char)needle[j])) {
        break;
      }
    }
    if (j == nlen)
      return 1;
  }
  return 0;
}

int siri_mixable_match_zll_request(const char *path, size_t path_len,
                                   const uint8_t *body, size_t body_len) {
  if (path_contains_ci(path, path_len, "zll"))
    return 1;
  if (mem_contains_ascii(body, body_len, SIRI_ZLL_PLIST_MARKER))
    return 1;
  return 0;
}

int siri_mixable_write_zll_dump(const char *path, const uint8_t *body,
                                size_t body_len) {
  int fd;
  size_t to_write;
  size_t written = 0;

  if (!path || !*path || !body || body_len == 0)
    return 0;
  to_write =
      body_len > SIRI_ZLL_DUMP_MAX_BYTES ? SIRI_ZLL_DUMP_MAX_BYTES : body_len;

  fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0)
    return 0;

  while (written < to_write) {
    ssize_t n = write(fd, body + written, to_write - written);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      close(fd);
      return 0;
    }
    if (n == 0) {
      close(fd);
      return 0;
    }
    written += (size_t)n;
  }

  close(fd);
  return 1;
}

/* ── CFLite symbol table (resolved lazily under mutex) ───────────────────── */

typedef void *(*siri_cf_str_t)(void *, const char *, uint32_t);
typedef int (*siri_cf_getcstr_t)(const void *, char *, long, uint32_t);
typedef void (*siri_cf_rel_t)(const void *);
typedef unsigned long (*siri_cf_typeid_fn_t)(const void *);
typedef unsigned long (*siri_cf_get_typeid_t)(void);
typedef void *(*siri_cf_dict_create_t)(void *, long, const void *,
                                       const void *);
typedef const void *(*siri_cf_dict_get_t)(const void *, const void *);
typedef void (*siri_cf_dict_set_t)(void *, const void *, const void *);
typedef int (*siri_cf_dict_set_bool_t)(void *, const void *, int);
typedef void (*siri_cf_dict_set_int64_t)(void *, const void *, int64_t);
typedef int64_t (*siri_cf_dict_get_int64_t)(const void *, const void *,
                                            int32_t *);
typedef void *(*siri_cf_arr_create_t)(void *, long, const void *);
typedef long (*siri_cf_arr_count_t)(const void *);
typedef const void *(*siri_cf_arr_at_t)(const void *, long);
typedef void (*siri_cf_arr_append_t)(void *, const void *);

static struct {
  int ready;
  siri_cf_str_t str;
  siri_cf_getcstr_t get_cstr;
  siri_cf_rel_t release;
  siri_cf_typeid_fn_t get_type_id;
  siri_cf_get_typeid_t array_type_id;
  siri_cf_get_typeid_t string_type_id;
  siri_cf_get_typeid_t dict_type_id;
  siri_cf_dict_create_t dict_create;
  siri_cf_dict_get_t dict_get;
  siri_cf_dict_set_t dict_set;
  siri_cf_dict_set_bool_t dict_set_bool;
  siri_cf_dict_set_int64_t dict_set_int64;
  siri_cf_dict_get_int64_t dict_get_int64;
  siri_cf_arr_create_t arr_create;
  siri_cf_arr_count_t arr_count;
  siri_cf_arr_at_t arr_at;
  siri_cf_arr_append_t arr_append;
  const void *arr_cb;
  const void *dict_key_cb;
  const void *dict_val_cb;
  const void *bool_false;
} g_cf;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_call_cond = PTHREAD_COND_INITIALIZER;
static void *g_negotiated_session;
static struct sockaddr_storage g_last_peer;
static socklen_t g_last_peer_len;
static int g_has_last_peer;
static int g_aux_endian_known;
static int g_aux_is_be = 1;
static int g_call_active;
static int g_sse_pcm_open;

void siri_mixable_set_call_active(int active) {
  pthread_mutex_lock(&g_lock);
  g_call_active = active ? 1 : 0;
  if (g_call_active && g_sse_pcm_open) {
    struct timeval tv;
    struct timespec ts;
    gettimeofday(&tv, NULL);
    ts.tv_sec = tv.tv_sec;
    ts.tv_nsec = (long)tv.tv_usec * 1000L + 150000000L;
    if (ts.tv_nsec >= 1000000000L) {
      ts.tv_sec += 1;
      ts.tv_nsec -= 1000000000L;
    }
    while (g_call_active && g_sse_pcm_open) {
      if (pthread_cond_timedwait(&g_call_cond, &g_lock, &ts) != 0)
        break;
    }
  }
  pthread_mutex_unlock(&g_lock);
}

/* ── Type 106 (AudioAux) & Type 107 (OutOfBandAVVCAudio) stream state ───── */

static int cf_dict_set_int64(void *dict, const char *key_name, int64_t val);

typedef struct {
  int active;
  int stop;
  int fd4;
  int fd6;
  uint16_t data_port;
  uint16_t remote_port;
  int64_t stream_id;
  uint64_t audio_format;
  int has_key;
  uint8_t key[32];
  int has_thread;
  pthread_t thread;
} siri_rtp_stream_t;

static siri_rtp_stream_t g_stream_106 = {.fd4 = -1, .fd6 = -1};
static siri_rtp_stream_t g_stream_107 = {.fd4 = -1, .fd6 = -1};

#ifdef __QNXNTO__
typedef int (*siri_snd_open_name_t)(snd_pcm_t **, char *, int);
typedef int (*siri_snd_close_t)(snd_pcm_t *);
typedef unsigned int (*siri_snd_disable_t)(snd_pcm_t *, unsigned int);
typedef int (*siri_snd_params_t)(snd_pcm_t *, snd_pcm_channel_params_t *);
typedef int (*siri_snd_prepare_t)(snd_pcm_t *, int);
typedef int (*siri_snd_flush_t)(snd_pcm_t *, int);
typedef ssize_t (*siri_snd_write_t)(snd_pcm_t *, const void *, size_t);
typedef ssize_t (*siri_snd_read_t)(snd_pcm_t *, void *, size_t);

static struct {
  int resolved;
  siri_snd_open_name_t open_name;
  siri_snd_close_t close_pcm;
  siri_snd_disable_t set_disable;
  siri_snd_params_t params;
  siri_snd_prepare_t prepare;
  siri_snd_flush_t flush;
  siri_snd_write_t write_pcm;
  siri_snd_read_t read_pcm;
} g_qsa;

static int siri_qsa_init(void) {
  pthread_mutex_lock(&g_lock);
  if (!g_qsa.resolved) {
    g_qsa.open_name =
        (siri_snd_open_name_t)dlsym(RTLD_DEFAULT, "snd_pcm_open_name");
    g_qsa.close_pcm = (siri_snd_close_t)dlsym(RTLD_DEFAULT, "snd_pcm_close");
    g_qsa.set_disable =
        (siri_snd_disable_t)dlsym(RTLD_DEFAULT, "snd_pcm_plugin_set_disable");
    g_qsa.params =
        (siri_snd_params_t)dlsym(RTLD_DEFAULT, "snd_pcm_plugin_params");
    g_qsa.prepare =
        (siri_snd_prepare_t)dlsym(RTLD_DEFAULT, "snd_pcm_plugin_prepare");
    g_qsa.flush = (siri_snd_flush_t)dlsym(RTLD_DEFAULT, "snd_pcm_plugin_flush");
    g_qsa.write_pcm =
        (siri_snd_write_t)dlsym(RTLD_DEFAULT, "snd_pcm_plugin_write");
    g_qsa.read_pcm =
        (siri_snd_read_t)dlsym(RTLD_DEFAULT, "snd_pcm_plugin_read");
    g_qsa.resolved =
        (g_qsa.open_name && g_qsa.close_pcm && g_qsa.set_disable &&
         g_qsa.params && g_qsa.prepare && g_qsa.write_pcm && g_qsa.read_pcm)
            ? 1
            : -1;
  }
  pthread_mutex_unlock(&g_lock);
  return g_qsa.resolved == 1;
}

static snd_pcm_t *siri_qsa_open_ann3(void) {
  snd_pcm_t *pcm = NULL;
  snd_pcm_channel_params_t p;
  int rc;

  if (!siri_qsa_init())
    return NULL;
  rc = g_qsa.open_name(&pcm, (char *)"ann3_dio_ann", SND_PCM_OPEN_PLAYBACK);
  if (rc != 0 || !pcm) {
    LOG_WARN(LOG_MODULE, "ann3_dio_ann open failed rc=%d", rc);
    return NULL;
  }
  (void)g_qsa.set_disable(pcm, PLUGIN_DISABLE_MMAP);
  memset(&p, 0, sizeof(p));
  p.channel = SND_PCM_CHANNEL_PLAYBACK;
  p.mode = SND_PCM_MODE_BLOCK;
  p.start_mode = SND_PCM_START_DATA;
  p.stop_mode = SND_PCM_STOP_STOP;
  p.format.interleave = 1;
  p.format.format = SND_PCM_SFMT_S16_LE;
  p.format.rate = 48000;
  p.format.voices = 1;
  p.buf.block.frag_size = 1536;
  p.buf.block.frags_min = 1;
  p.buf.block.frags_max = 4;
  rc = g_qsa.params(pcm, &p);
  if (rc != 0) {
    LOG_WARN(LOG_MODULE, "ann3_dio_ann params failed rc=%d", rc);
    g_qsa.close_pcm(pcm);
    return NULL;
  }
  rc = g_qsa.prepare(pcm, SND_PCM_CHANNEL_PLAYBACK);
  if (rc != 0) {
    LOG_WARN(LOG_MODULE, "ann3_dio_ann prepare failed rc=%d", rc);
    g_qsa.close_pcm(pcm);
    return NULL;
  }
  {
    uint8_t silence[1536];
    memset(silence, 0, sizeof(silence));
    (void)g_qsa.write_pcm(pcm, silence, sizeof(silence));
    (void)g_qsa.write_pcm(pcm, silence, sizeof(silence));
  }
  LOG_WARN(LOG_MODULE, "ann3_dio_ann opened 48kHz mono for AudioAux (106)");
  return pcm;
}

static snd_pcm_t *siri_qsa_open_sse(void) {
  snd_pcm_t *pcm = NULL;
  snd_pcm_channel_params_t p;
  int rc;

  if (!siri_qsa_init())
    return NULL;
  rc = g_qsa.open_name(&pcm, (char *)"sse_bundle_1", SND_PCM_OPEN_CAPTURE);
  if (rc != 0 || !pcm) {
    LOG_WARN(LOG_MODULE, "sse_bundle_1 open failed rc=%d", rc);
    return NULL;
  }
  (void)g_qsa.set_disable(pcm, PLUGIN_DISABLE_MMAP);
  memset(&p, 0, sizeof(p));
  p.channel = SND_PCM_CHANNEL_CAPTURE;
  p.mode = SND_PCM_MODE_BLOCK;
  p.start_mode = SND_PCM_START_DATA;
  p.stop_mode = SND_PCM_STOP_STOP;
  p.format.interleave = 1;
  p.format.format = SND_PCM_SFMT_S16_LE;
  p.format.rate = 48000;
  p.format.voices = 3;
  p.buf.block.frag_size = 4608;
  p.buf.block.frags_min = 1;
  p.buf.block.frags_max = 4;
  rc = g_qsa.params(pcm, &p);
  if (rc != 0) {
    LOG_WARN(LOG_MODULE, "sse_bundle_1 params failed rc=%d", rc);
    g_qsa.close_pcm(pcm);
    return NULL;
  }
  rc = g_qsa.prepare(pcm, SND_PCM_CHANNEL_CAPTURE);
  if (rc != 0) {
    LOG_WARN(LOG_MODULE, "sse_bundle_1 prepare failed rc=%d", rc);
    g_qsa.close_pcm(pcm);
    return NULL;
  }
  LOG_WARN(LOG_MODULE, "sse_bundle_1 opened 48kHz 3ch for csd_capture_sse");
  return pcm;
}
#endif /* __QNXNTO__ */

static int siri_rtp_extract_payload(const uint8_t *pkt, size_t len,
                                    const uint8_t **out_pay, size_t *out_len) {
  size_t hdr, cc;

  if (!pkt || len < 12 || (pkt[0] >> 6) != 2)
    return 0;
  cc = (size_t)(pkt[0] & 0x0f);
  hdr = 12 + cc * 4;
  if (hdr > len)
    return 0;
  if (pkt[0] & 0x10) {
    size_t ext_words;
    if (hdr + 4 > len)
      return 0;
    ext_words = ((size_t)pkt[hdr + 2] << 8) | (size_t)pkt[hdr + 3];
    hdr += 4 + ext_words * 4;
    if (hdr > len)
      return 0;
  }
  if (pkt[0] & 0x20) {
    size_t pad = pkt[len - 1];
    if (pad > 0 && pad <= len - hdr)
      len -= pad;
  }
  if (len <= hdr)
    return 0;
  *out_pay = pkt + hdr;
  *out_len = len - hdr;
  return 1;
}

#ifdef __QNXNTO__
static void siri_qsa_write_exact(snd_pcm_t *pcm, const uint8_t *buf,
                                 size_t len) {
  size_t written = 0;

  while (written < len) {
    ssize_t w = g_qsa.write_pcm(pcm, buf + written, len - written);
    if (w > 0) {
      written += (size_t)w;
    } else {
      if (g_qsa.prepare(pcm, SND_PCM_CHANNEL_PLAYBACK) != 0)
        break;
      w = g_qsa.write_pcm(pcm, buf + written, len - written);
      if (w > 0)
        written += (size_t)w;
      else
        break;
    }
  }
}
#endif

static void siri_aux_track_tts(const int16_t *pcm48, size_t samples);

static void *siri_aux_rx_thread(void *arg) {
  siri_rtp_stream_t *st = (siri_rtp_stream_t *)arg;
  uint8_t pkt[4096];
#ifdef __QNXNTO__
  int16_t up_buf[4096];
  uint8_t frag_buf[1536];
  size_t frag_fill = 0;
  snd_pcm_t *pcm = NULL;
  int open_failed = 0;
  int mic_routed = 0;
  uint16_t saved_mic_out = 3;
  int16_t prev_sample = 0;
#if HOOK_WIRELESS
  OpusDecoder *opus_dec = NULL;
  int16_t opus_pcm[2048];
  cp_audio_geometry opus_geom;
  int opus_init_done = 0;
  uint64_t fmt106 = 0;
  int has_key = 0;
  uint8_t key[32];
  uint8_t plain_buf[4096];
  uint32_t prev_rtp_ts = 0;
  memset(&opus_geom, 0, sizeof(opus_geom));
  memset(key, 0, sizeof(key));
  pthread_mutex_lock(&g_lock);
  fmt106 = st->audio_format;
  has_key = st->has_key;
  if (has_key)
    memcpy(key, st->key, 32);
  pthread_mutex_unlock(&g_lock);
#endif
#endif
  uint32_t rx_pkts = 0;

  for (;;) {
    struct pollfd pfds[2];
    nfds_t nfds = 0;
    int stop, fd4, fd6, rc;

    pthread_mutex_lock(&g_lock);
    stop = st->stop;
    fd4 = st->fd4;
    fd6 = st->fd6;
    pthread_mutex_unlock(&g_lock);
    if (stop || (fd4 < 0 && fd6 < 0))
      break;

    if (fd4 >= 0) {
      pfds[nfds].fd = fd4;
      pfds[nfds].events = POLLIN;
      nfds++;
    }
    if (fd6 >= 0) {
      pfds[nfds].fd = fd6;
      pfds[nfds].events = POLLIN;
      nfds++;
    }
    rc = poll(pfds, nfds, 50);
    if (rc <= 0)
      continue;

    for (nfds_t k = 0; k < nfds; ++k) {
      struct sockaddr_storage src;
      socklen_t slen = sizeof(src);
      ssize_t n;
      const uint8_t *pay = NULL;
      size_t pay_len = 0;

      if (!(pfds[k].revents & POLLIN))
        continue;
      n = recvfrom(pfds[k].fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&src,
                   &slen);
      if (n < 0)
        continue;
      if (!siri_rtp_extract_payload(pkt, (size_t)n, &pay, &pay_len))
        continue;

#if HOOK_WIRELESS
      if (has_key) {
        if ((size_t)n <= 36 || (size_t)n - 36 > sizeof(plain_buf) ||
            pkt[0] != 0x80)
          continue;
        if (cp_pair_open(key, pkt + n - 8, pkt + 4, 8, pkt + 12,
                         (size_t)n - 36, pkt + n - 24, plain_buf) != 0) {
          if (rx_pkts < 3) {
            LOG_WARN(LOG_MODULE, "106 AudioAux: AEAD decrypt failed n=%d",
                     (int)n);
          }
          continue;
        }
        pay = plain_buf;
        pay_len = (size_t)n - 36;
      }
#endif

      rx_pkts++;
      if (rx_pkts == 1) {
        pthread_mutex_lock(&g_lock);
        memcpy(&g_last_peer, &src, sizeof(src));
        g_last_peer_len = slen;
        g_has_last_peer = 1;
        pthread_mutex_unlock(&g_lock);
        LOG_WARN(LOG_MODULE,
                 "106 AudioAux: first RTP packet bytes=%u family=%d pt=%u "
                 "hdr=%u pay=%02x%02x %02x%02x",
                 (unsigned)pay_len, (int)src.ss_family,
                 (unsigned)(pkt[1] & 0x7f), (unsigned)((size_t)(pay - pkt)),
                 pay_len > 0 ? pay[0] : 0, pay_len > 1 ? pay[1] : 0,
                 pay_len > 2 ? pay[2] : 0, pay_len > 3 ? pay[3] : 0);
      }

#ifdef __QNXNTO__
      if (!pcm && !open_failed) {
        pcm = siri_qsa_open_ann3();
        if (!pcm)
          open_failed = 1;
      }
      if (pcm && pay_len >= 1) {
        size_t in_samples = 0;
        size_t i, out_bytes = 0, off = 0;
        const uint8_t *out_ptr = (const uint8_t *)up_buf;
#if HOOK_WIRELESS
        if ((fmt106 & CP_AUDIO_OPUS) != 0) {
          uint32_t rtp_ts_pkt = ((uint32_t)pkt[4] << 24) |
                                ((uint32_t)pkt[5] << 16) |
                                ((uint32_t)pkt[6] << 8) | (uint32_t)pkt[7];
          if (!opus_init_done) {
            int oerr = 0;
            opus_init_done = 1;
            if (cp_audio_geometry_for(fmt106, &opus_geom) == 0) {
              opus_dec =
                  opus_decoder_create((opus_int32)opus_geom.rate, 1, &oerr);
              if (oerr != OPUS_OK)
                opus_dec = NULL;
            }
            LOG_WARN(
                LOG_MODULE,
                "106 AudioAux: Opus decoder init fmt=0x%llx rate=%u dec=%p",
                (unsigned long long)fmt106, opus_geom.rate, (void *)opus_dec);
          }
          if (opus_dec) {
            int dec_n = opus_decode(opus_dec, pay, (opus_int32)pay_len,
                                    opus_pcm, 2048, 0);
            if (rx_pkts == 2) {
              LOG_WARN(LOG_MODULE,
                       "106 AudioAux: pkt2 ts_delta=%u dec_n=%d bytes=%u",
                       (unsigned)(rtp_ts_pkt - prev_rtp_ts), dec_n,
                       (unsigned)pay_len);
            }
            if (dec_n > 0) {
              unsigned dec_frames = (unsigned)dec_n;
              if (opus_geom.rate == 48000) {
                size_t max_in = sizeof(up_buf) / sizeof(int16_t);
                in_samples = dec_frames < max_in ? dec_frames : max_in;
                memcpy(up_buf, opus_pcm, in_samples * sizeof(int16_t));
                out_bytes = in_samples * 2;
              } else if (opus_geom.rate == 16000) {
                size_t max_in = sizeof(up_buf) / (3 * sizeof(int16_t));
                in_samples = dec_frames < max_in ? dec_frames : max_in;
                for (i = 0; i < in_samples; ++i) {
                  int16_t s = opus_pcm[i];
                  up_buf[i * 3] =
                      (int16_t)((2 * (int32_t)prev_sample + (int32_t)s) / 3);
                  up_buf[i * 3 + 1] =
                      (int16_t)(((int32_t)prev_sample + 2 * (int32_t)s) / 3);
                  up_buf[i * 3 + 2] = s;
                  prev_sample = s;
                }
                out_bytes = in_samples * 6;
              } else {
                size_t max_in = sizeof(up_buf) / (2 * sizeof(int16_t));
                in_samples = dec_frames < max_in ? dec_frames : max_in;
                for (i = 0; i < in_samples; ++i) {
                  int16_t s = opus_pcm[i];
                  up_buf[i * 2] =
                      (int16_t)(((int32_t)prev_sample + (int32_t)s) >> 1);
                  up_buf[i * 2 + 1] = s;
                  prev_sample = s;
                }
                out_bytes = in_samples * 4;
              }
            }
          }
          prev_rtp_ts = rtp_ts_pkt;
        } else if (pay_len >= 2)
#else
        if (pay_len >= 2)
#endif
        {
          size_t max_in = sizeof(up_buf) / (2 * sizeof(int16_t));
          int is_be;
          int known;
          in_samples = pay_len / 2;

          if (in_samples > max_in)
            in_samples = max_in;

          pthread_mutex_lock(&g_lock);
          known = g_aux_endian_known;
          is_be = g_aux_is_be;
          pthread_mutex_unlock(&g_lock);

          if (!known && in_samples >= 4) {
            int32_t max_le = 0, max_be = 0;
            uint64_t diff_le = 0, diff_be = 0;
            int16_t p_le = 0, p_be = 0;
            for (i = 0; i < in_samples; ++i) {
              uint16_t raw;
              int16_t v_le, v_be;
              int32_t a_le, a_be;
              memcpy(&raw, pay + i * 2, 2);
              v_le = (int16_t)raw;
              v_be = (int16_t)((raw >> 8) | (raw << 8));
              a_le = v_le < 0 ? -(int32_t)v_le : (int32_t)v_le;
              a_be = v_be < 0 ? -(int32_t)v_be : (int32_t)v_be;
              if (a_le > max_le)
                max_le = a_le;
              if (a_be > max_be)
                max_be = a_be;
              if (i > 0) {
                int32_t d_le = (int32_t)v_le - (int32_t)p_le;
                int32_t d_be = (int32_t)v_be - (int32_t)p_be;
                diff_le += (uint64_t)(d_le < 0 ? -d_le : d_le);
                diff_be += (uint64_t)(d_be < 0 ? -d_be : d_be);
              }
              p_le = v_le;
              p_be = v_be;
            }
            if (max_le >= 512 || max_be >= 512) {
              is_be = (diff_be < diff_le) ? 1 : 0;
              pthread_mutex_lock(&g_lock);
              g_aux_is_be = is_be;
              g_aux_endian_known = 1;
              pthread_mutex_unlock(&g_lock);
              LOG_WARN(LOG_MODULE,
                       "106 AudioAux: detected endian=%s diff_le=%llu "
                       "diff_be=%llu max_le=%d max_be=%d",
                       is_be ? "BE" : "LE", (unsigned long long)diff_le,
                       (unsigned long long)diff_be, (int)max_le, (int)max_be);
            }
          }

          for (i = 0; i < in_samples; ++i) {
            uint16_t raw;
            int16_t s;
            memcpy(&raw, pay + i * 2, 2);
            s = is_be ? (int16_t)((raw >> 8) | (raw << 8)) : (int16_t)raw;
            up_buf[i * 2] = (int16_t)(((int32_t)prev_sample + (int32_t)s) >> 1);
            up_buf[i * 2 + 1] = s;
            prev_sample = s;
          }
          out_bytes = in_samples * 4;
        }
        siri_aux_track_tts((const int16_t *)out_ptr, out_bytes / 2);
        while (off < out_bytes) {
          size_t take = sizeof(frag_buf) - frag_fill;
          if (take > out_bytes - off)
            take = out_bytes - off;
          memcpy(frag_buf + frag_fill, out_ptr + off, take);
          frag_fill += take;
          off += take;
          if (frag_fill == sizeof(frag_buf)) {
            siri_qsa_write_exact(pcm, frag_buf, sizeof(frag_buf));
            frag_fill = 0;
          }
        }
      }
#endif
    }
  }

#ifdef __QNXNTO__
#if HOOK_WIRELESS
  if (opus_dec)
    opus_decoder_destroy(opus_dec);
#endif
  if (pcm) {
    if (frag_fill > 0) {
      memset(frag_buf + frag_fill, 0, sizeof(frag_buf) - frag_fill);
      siri_qsa_write_exact(pcm, frag_buf, sizeof(frag_buf));
    }
    if (g_qsa.flush)
      (void)g_qsa.flush(pcm, SND_PCM_CHANNEL_PLAYBACK);
    (void)g_qsa.close_pcm(pcm);
  }
#endif
  LOG_WARN(LOG_MODULE, "106 AudioAux: stopped rx_pkts=%u", (unsigned)rx_pkts);
  return NULL;
}

int siri_mixable_is_active(void) {
  int active;
  pthread_mutex_lock(&g_lock);
  active = (g_stream_107.active != 0 && !g_call_active);
  pthread_mutex_unlock(&g_lock);
  return active;
}

static uint64_t g_aux_tts_until_ms;
static int g_aux_tts_suppress = -1;

static uint64_t siri_monotonic_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void siri_aux_track_tts(const int16_t *pcm48, size_t samples) {
  size_t i;
  int active = 0;
  for (i = 0; i < samples; ++i) {
    int32_t a = pcm48[i] < 0 ? -(int32_t)pcm48[i] : (int32_t)pcm48[i];
    if (a >= 250) {
      active = 1;
      break;
    }
  }
  if (active) {
    uint64_t until = siri_monotonic_ms() + 350ULL;
    pthread_mutex_lock(&g_lock);
    if (until > g_aux_tts_until_ms)
      g_aux_tts_until_ms = until;
    pthread_mutex_unlock(&g_lock);
  }
}

static int siri_aux_tts_is_active(void) {
  uint64_t now, until;
  if (g_aux_tts_suppress < 0) {
    const char *v = getenv("CARPLAY_SIRI_SUPPRESS_TTS_ECHO");
    g_aux_tts_suppress = (v && strcmp(v, "0") == 0) ? 0 : 1;
  }
  if (!g_aux_tts_suppress)
    return 0;
  now = siri_monotonic_ms();
  pthread_mutex_lock(&g_lock);
  until = g_aux_tts_until_ms;
  pthread_mutex_unlock(&g_lock);
  return now < until;
}

typedef struct {
  int32_t threshold;
  int32_t gain_q15;
  int32_t floor_q15;
  int32_t cur_q15;
  int32_t release_step;
  int hold_frames;
} siri_mic_gate_t;

static int32_t siri_mic_env_i32(const char *name, int32_t def_val, int32_t min_v,
                                int32_t max_v) {
  const char *v = getenv(name);
  char *end = NULL;
  long parsed;
  if (!v || !v[0])
    return def_val;
  parsed = strtol(v, &end, 10);
  if (end == v || *end != '\0')
    return def_val;
  if (parsed < min_v)
    return min_v;
  if (parsed > max_v)
    return max_v;
  return (int32_t)parsed;
}

static void siri_mic_gate_init(siri_mic_gate_t *g) {
  memset(g, 0, sizeof(*g));
  g->threshold = siri_mic_env_i32("CARPLAY_SIRI_MIC_GATE_THRESHOLD", 550, 0, 16384);
  g->gain_q15 = siri_mic_env_i32("CARPLAY_SIRI_MIC_GAIN_Q15", 24576, 1024, 32768);
  g->floor_q15 = g->threshold > 0 ? (g->gain_q15 / 3) : g->gain_q15;
  g->cur_q15 = g->floor_q15;
  g->release_step = (g->gain_q15 - g->floor_q15) / 10;
  if (g->release_step < 1)
    g->release_step = 1;
}

/* Measure pre-AGC raw mic peak and apply smooth hold/release gate + output
 * attenuation to post-SSE speech so cabin noise/ducked media are not boosted
 * by Siri_1.bsd's AGC. */
static void siri_mic_gate_process(siri_mic_gate_t *g, const int16_t *raw_in,
                                  int16_t *out, size_t n) {
  int32_t raw_peak = 0;
  size_t i;
  if (siri_aux_tts_is_active()) {
    g->hold_frames = 0;
    g->cur_q15 = 0;
    memset(out, 0, n * sizeof(int16_t));
    return;
  }
  if (g->threshold > 0 && raw_in) {
    for (i = 0; i < n; ++i) {
      int32_t a = raw_in[i] < 0 ? -(int32_t)raw_in[i] : (int32_t)raw_in[i];
      if (a > raw_peak)
        raw_peak = a;
    }
    if (raw_peak >= g->threshold) {
      g->hold_frames = 25; /* ~400 ms at 16 ms/frame */
      g->cur_q15 = g->gain_q15;
    } else if (g->hold_frames > 0) {
      g->hold_frames--;
      g->cur_q15 = g->gain_q15;
    } else if (g->cur_q15 > g->floor_q15) {
      g->cur_q15 -= g->release_step;
      if (g->cur_q15 < g->floor_q15)
        g->cur_q15 = g->floor_q15;
    }
  } else {
    g->cur_q15 = g->gain_q15;
  }
  if (g->cur_q15 >= 32768)
    return;
  for (i = 0; i < n; ++i) {
    int32_t s = ((int32_t)out[i] * g->cur_q15) >> 15;
    if (s > 32767)
      s = 32767;
    else if (s < -32768)
      s = -32768;
    out[i] = (int16_t)s;
  }
}

#ifdef __QNXNTO__
typedef struct {
  uint16_t num_bsd;
  uint16_t pad;
  const void *blobs[3];
  uint32_t sizes[3];
} siri_sse_init_cfg_t;

typedef int (*siri_sse_create_fn)(void **, int, int);
typedef int (*siri_sse_init_fn)(void *, const siri_sse_init_cfg_t *);
typedef int (*siri_sse_process_fn)(void *, const int16_t *[4],
                                   const int16_t *[4], int16_t *[4],
                                   int16_t *[4], void *, void *);
typedef int (*siri_sse_destroy_fn)(void **);

typedef struct {
  int ready;
  int failed;
  void *lib;
  void *handle;
  void *blob;
  siri_sse_create_fn create_fn;
  siri_sse_init_fn init_fn;
  siri_sse_process_fn process_fn;
  siri_sse_destroy_fn destroy_fn;
  uint16_t num_mic;
  uint16_t frame_len;
  int16_t in0[256];
  int16_t in1[256];
  int16_t in2[256];
  uint32_t fill;
  int16_t prev_out16;
  int32_t max_out_peak;
} siri_sse_ctx_t;

static void siri_sse_destroy(siri_sse_ctx_t *ctx) {
  if (!ctx)
    return;
  if (ctx->handle && ctx->destroy_fn)
    (void)ctx->destroy_fn(&ctx->handle);
  ctx->handle = NULL;
  if (ctx->lib)
    dlclose(ctx->lib);
  ctx->lib = NULL;
  free(ctx->blob);
  ctx->blob = NULL;
  ctx->ready = 0;
}

static void siri_sse_init(siri_sse_ctx_t *ctx) {
  static const char *const k_bsds[] = {
      "/mnt/app/eso/sse/Siri_1.bsd",
      "/mnt/app/eso/sse/HFP_2_WB.bsd",
  };
  const char *loaded_path = NULL;
  FILE *f = NULL;
  long sz = 0;
  siri_sse_init_cfg_t cfg;
  int rc;
  const uint16_t *hu16;

  memset(ctx, 0, sizeof(*ctx));
  ctx->lib = dlopen("/mnt/app/eso/lib/libsse.so", RTLD_LAZY);
  if (!ctx->lib) {
    LOG_WARN(LOG_MODULE, "107 OutOfBandAVVC: dlopen libsse.so failed: %s",
             dlerror());
    ctx->failed = 1;
    return;
  }
  ctx->create_fn = (siri_sse_create_fn)dlsym(ctx->lib, "sseCreate");
  ctx->init_fn = (siri_sse_init_fn)dlsym(ctx->lib, "sseInitialize");
  ctx->process_fn = (siri_sse_process_fn)dlsym(ctx->lib, "sseProcess");
  ctx->destroy_fn = (siri_sse_destroy_fn)dlsym(ctx->lib, "sseDestroy");
  if (!ctx->create_fn || !ctx->init_fn || !ctx->process_fn ||
      !ctx->destroy_fn) {
    LOG_WARN(LOG_MODULE, "107 OutOfBandAVVC: libsse.so missing symbols");
    siri_sse_destroy(ctx);
    ctx->failed = 1;
    return;
  }

  for (size_t i = 0; i < sizeof(k_bsds) / sizeof(k_bsds[0]); ++i) {
    f = fopen(k_bsds[i], "rb");
    if (f) {
      loaded_path = k_bsds[i];
      break;
    }
  }
  if (!f) {
    LOG_WARN(LOG_MODULE, "107 OutOfBandAVVC: no SSE .bsd found");
    siri_sse_destroy(ctx);
    ctx->failed = 1;
    return;
  }
  if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) <= 0 ||
      fseek(f, 0, SEEK_SET) != 0) {
    fclose(f);
    siri_sse_destroy(ctx);
    ctx->failed = 1;
    return;
  }
  ctx->blob = malloc((size_t)sz);
  if (!ctx->blob || fread(ctx->blob, 1, (size_t)sz, f) != (size_t)sz) {
    fclose(f);
    siri_sse_destroy(ctx);
    ctx->failed = 1;
    return;
  }
  fclose(f);

  rc = ctx->create_fn(&ctx->handle, 0, 0);
  if (rc != 0 || !ctx->handle) {
    LOG_WARN(LOG_MODULE, "107 OutOfBandAVVC: sseCreate failed rc=%d", rc);
    siri_sse_destroy(ctx);
    ctx->failed = 1;
    return;
  }

  memset(&cfg, 0, sizeof(cfg));
  cfg.num_bsd = 1;
  cfg.blobs[0] = ctx->blob;
  cfg.sizes[0] = (uint32_t)sz;
  rc = ctx->init_fn(ctx->handle, &cfg);
  if (rc != 0) {
    LOG_WARN(LOG_MODULE, "107 OutOfBandAVVC: sseInitialize(%s) failed rc=%d",
             loaded_path, rc);
    siri_sse_destroy(ctx);
    ctx->failed = 1;
    return;
  }

  hu16 = (const uint16_t *)ctx->handle;
  ctx->num_mic = hu16[42 / 2];
  ctx->frame_len = hu16[50 / 2];
  if (ctx->frame_len != 256 || ctx->num_mic == 0 || ctx->num_mic > 3) {
    LOG_WARN(LOG_MODULE,
             "107 OutOfBandAVVC: unexpected SSE params bsd=%s mic=%u frame=%u",
             loaded_path, (unsigned)ctx->num_mic, (unsigned)ctx->frame_len);
    siri_sse_destroy(ctx);
    ctx->failed = 1;
    return;
  }

  ctx->ready = 1;
  LOG_WARN(
      LOG_MODULE,
      "107 OutOfBandAVVC: SSE ready bsd=%s num_mic=%u frame=%u (16kHz->24kHz)",
      loaded_path, (unsigned)ctx->num_mic, (unsigned)ctx->frame_len);
}

static void siri_oovc_pack_sample(uint8_t *dst, int16_t s, int is_be) {
  if (is_be) {
    uint16_t u = (uint16_t)s;
    dst[0] = (uint8_t)(u >> 8);
    dst[1] = (uint8_t)(u & 0xff);
  } else {
    memcpy(dst, &s, 2);
  }
}

static void siri_oovc_send_rtp(int peer_fd, const struct sockaddr_storage *peer,
                               socklen_t peer_len, uint8_t *tx_pkt,
                               size_t payload_bytes, uint32_t ts_step,
                               uint16_t *rtp_seq, uint32_t *rtp_ts,
                               uint32_t *tx_pkts, int has_key,
                               const uint8_t key[32], uint64_t *send_nonce) {
  size_t total_len = 12 + payload_bytes;
  tx_pkt[0] = 0x80;
  tx_pkt[1] = 107;
  tx_pkt[2] = (uint8_t)(*rtp_seq >> 8);
  tx_pkt[3] = (uint8_t)(*rtp_seq & 0xff);
  tx_pkt[4] = (uint8_t)(*rtp_ts >> 24);
  tx_pkt[5] = (uint8_t)(*rtp_ts >> 16);
  tx_pkt[6] = (uint8_t)(*rtp_ts >> 8);
  tx_pkt[7] = (uint8_t)(*rtp_ts & 0xff);
  tx_pkt[8] = 'S';
  tx_pkt[9] = 'I';
  tx_pkt[10] = 'R';
  tx_pkt[11] = 'I';
  (*rtp_seq)++;
  *rtp_ts += ts_step;
#if HOOK_WIRELESS
  if (has_key && key && send_nonce) {
    uint8_t plain_tmp[768];
    uint8_t nonce[8];
    uint64_t nc = (*send_nonce)++;
    if (payload_bytes <= sizeof(plain_tmp)) {
      memcpy(plain_tmp, tx_pkt + 12, payload_bytes);
      for (int ni = 0; ni < 8; ++ni)
        nonce[ni] = (uint8_t)(nc >> (ni * 8));
      cp_pair_seal(key, nonce, tx_pkt + 4, 8, plain_tmp, payload_bytes,
                   tx_pkt + 12, tx_pkt + 12 + payload_bytes);
      memcpy(tx_pkt + 12 + payload_bytes + 16, nonce, 8);
      total_len += 24;
    }
  }
#else
  (void)has_key;
  (void)key;
  (void)send_nonce;
#endif
  (void)sendto(peer_fd, tx_pkt, total_len, 0, (const struct sockaddr *)peer,
               peer_len);
  (*tx_pkts)++;
}
#endif

static void *siri_oovc_tx_thread(void *arg) {
  siri_rtp_stream_t *st = (siri_rtp_stream_t *)arg;
  uint8_t pkt[512];
  struct sockaddr_storage peer;
  socklen_t peer_len = 0;
  int peer_fd = -1;
  int have_peer = 0;
#ifdef __QNXNTO__
  snd_pcm_t *sse_pcm = NULL;
  int sse_open_failed = 0;
  siri_sse_ctx_t sse;
  uint8_t sse_buf[4608];
  uint8_t tx_pkt[12 + 768 + 24];
  uint16_t rtp_seq = 1;
  uint32_t rtp_ts = 0;
  uint32_t zero_reads = 0;
  uint32_t nonzero_reads = 0;
  int has_key = 0;
  uint8_t key[32];
  uint64_t send_nonce = 0;
#if HOOK_WIRELESS
  cp_audio_codec *opus_enc = NULL;
  cp_audio_geometry opus_geom;
  int16_t opus_in[1024];
  uint32_t opus_fill = 0;
  uint64_t fmt107 = 0;
  memset(&opus_geom, 0, sizeof(opus_geom));
  memset(key, 0, sizeof(key));
  pthread_mutex_lock(&g_lock);
  fmt107 = st->audio_format;
  has_key = st->has_key;
  if (has_key)
    memcpy(key, st->key, 32);
  pthread_mutex_unlock(&g_lock);
  if ((fmt107 & CP_AUDIO_OPUS) != 0 &&
      cp_audio_geometry_for(fmt107, &opus_geom) == 0) {
    opus_enc = cp_audio_codec_create(fmt107, 1);
    LOG_WARN(LOG_MODULE,
             "107 OutOfBandAVVC: Opus encoder init fmt=0x%llx rate=%u "
             "frames=%u enc=%p",
             (unsigned long long)fmt107, opus_geom.rate, opus_geom.frames,
             (void *)opus_enc);
  }
#endif
  int32_t max_peak0 = 0, max_peak1 = 0, max_peak2 = 0;
  int logged_nonzero = 0;
  memset(&sse, 0, sizeof(sse));
  siri_mic_gate_t mic_gate;
  siri_mic_gate_init(&mic_gate);
#endif
  uint32_t tx_pkts = 0;

  memset(&peer, 0, sizeof(peer));
  for (;;) {
    int stop, fd4, fd6;

    pthread_mutex_lock(&g_lock);
    stop = st->stop;
    fd4 = st->fd4;
    fd6 = st->fd6;
    pthread_mutex_unlock(&g_lock);
    if (stop || (fd4 < 0 && fd6 < 0))
      break;

    if (!have_peer) {
      struct pollfd pfds[2];
      nfds_t nfds = 0;
      int rc;
      uint16_t remote_port;

      pthread_mutex_lock(&g_lock);
      remote_port = st->remote_port;
      if (remote_port > 0 && g_has_last_peer) {
        memcpy(&peer, &g_last_peer, sizeof(peer));
        peer_len = g_last_peer_len;
        if (peer.ss_family == AF_INET6 && fd6 >= 0) {
          ((struct sockaddr_in6 *)&peer)->sin6_port = htons(remote_port);
          peer_fd = fd6;
          have_peer = 1;
        } else if (peer.ss_family == AF_INET && fd4 >= 0) {
          ((struct sockaddr_in *)&peer)->sin_port = htons(remote_port);
          peer_fd = fd4;
          have_peer = 1;
        }
      }
      pthread_mutex_unlock(&g_lock);
      if (have_peer) {
        LOG_WARN(
            LOG_MODULE,
            "107 OutOfBandAVVC: using peer from 106+SETUP family=%d port=%u",
            (int)peer.ss_family, (unsigned)remote_port);
        continue;
      }

      if (fd4 >= 0) {
        pfds[nfds].fd = fd4;
        pfds[nfds].events = POLLIN;
        nfds++;
      }
      if (fd6 >= 0) {
        pfds[nfds].fd = fd6;
        pfds[nfds].events = POLLIN;
        nfds++;
      }
      rc = poll(pfds, nfds, 50);
      if (rc > 0) {
        for (nfds_t k = 0; k < nfds; ++k) {
          socklen_t plen = sizeof(peer);
          ssize_t n;
          if (!(pfds[k].revents & POLLIN))
            continue;
          n = recvfrom(pfds[k].fd, pkt, sizeof(pkt), 0,
                       (struct sockaddr *)&peer, &plen);
          if (n > 0) {
            have_peer = 1;
            peer_len = plen;
            peer_fd = pfds[k].fd;
            LOG_WARN(LOG_MODULE,
                     "107 OutOfBandAVVC: learned peer family=%d len=%d",
                     (int)peer.ss_family, (int)n);
            break;
          }
        }
      }
      continue;
    }

#ifdef __QNXNTO__
    {
      int call_active;
      pthread_mutex_lock(&g_lock);
      call_active = g_call_active;
      pthread_mutex_unlock(&g_lock);
      if (call_active) {
        if (sse_pcm) {
          (void)g_qsa.close_pcm(sse_pcm);
          sse_pcm = NULL;
          sse_open_failed = 0;
          pthread_mutex_lock(&g_lock);
          g_sse_pcm_open = 0;
          pthread_cond_broadcast(&g_call_cond);
          pthread_mutex_unlock(&g_lock);
          LOG_WARN(LOG_MODULE,
                   "107 OutOfBandAVVC: released sse_bundle_1 for phone call");
        }
        (void)poll(NULL, 0, 20);
        continue;
      }
    }
    if (!sse_pcm && !sse_open_failed) {
      sse_pcm = siri_qsa_open_sse();
      if (!sse_pcm) {
        sse_open_failed = 1;
      } else {
        pthread_mutex_lock(&g_lock);
        g_sse_pcm_open = 1;
        pthread_mutex_unlock(&g_lock);
      }
    }
    if (sse_pcm && !sse.ready && !sse.failed)
      siri_sse_init(&sse);
    if (sse_pcm) {
      ssize_t r = g_qsa.read_pcm(sse_pcm, sse_buf, sizeof(sse_buf));
      if (r >= 18) {
        uint32_t in_frames = (uint32_t)(r / 6);
        int32_t p0 = 0, p1 = 0, p2 = 0;
        int is_be;
        pthread_mutex_lock(&g_lock);
        is_be = g_aux_is_be;
        pthread_mutex_unlock(&g_lock);

        for (uint32_t i = 0; i < in_frames; ++i) {
          int16_t f[3];
          int32_t a0, a1, a2;
          memcpy(f, sse_buf + i * 6, 6);
          a0 = f[0] < 0 ? -(int32_t)f[0] : (int32_t)f[0];
          a1 = f[1] < 0 ? -(int32_t)f[1] : (int32_t)f[1];
          a2 = f[2] < 0 ? -(int32_t)f[2] : (int32_t)f[2];
          if (a0 > p0)
            p0 = a0;
          if (a1 > p1)
            p1 = a1;
          if (a2 > p2)
            p2 = a2;
        }
        if (p0 > max_peak0)
          max_peak0 = p0;
        if (p1 > max_peak1)
          max_peak1 = p1;
        if (p2 > max_peak2)
          max_peak2 = p2;
        if (p0 == 0 && p1 == 0 && p2 == 0) {
          zero_reads++;
        } else {
          nonzero_reads++;
          if (!logged_nonzero) {
            logged_nonzero = 1;
            LOG_WARN(LOG_MODULE,
                     "107 OutOfBandAVVC: first sse_bundle_1 nonzero "
                     "peaks=(%d,%d,%d) after zero=%u",
                     (int)p0, (int)p1, (int)p2, (unsigned)zero_reads);
          }
        }

        if (sse.ready) {
          uint32_t n16 = in_frames / 3;
          for (uint32_t i = 0; i < n16; ++i) {
            int16_t f0[3], f1[3], f2[3];
            memcpy(f0, sse_buf + (i * 3) * 6, 6);
            memcpy(f1, sse_buf + (i * 3 + 1) * 6, 6);
            memcpy(f2, sse_buf + (i * 3 + 2) * 6, 6);
            sse.in0[sse.fill] =
                (int16_t)(((int32_t)f0[0] + (int32_t)f1[0] + (int32_t)f2[0]) /
                          3);
            sse.in1[sse.fill] =
                (int16_t)(((int32_t)f0[1] + (int32_t)f1[1] + (int32_t)f2[1]) /
                          3);
            sse.in2[sse.fill] =
                (int16_t)(((int32_t)f0[2] + (int32_t)f1[2] + (int32_t)f2[2]) /
                          3);
            sse.fill++;
            if (sse.fill == 256) {
              int16_t out0[256], byp0[256];
              const int16_t *in_ptrs[4] = {sse.in0, sse.in1, sse.in2, NULL};
              int16_t *out_ptrs[4] = {out0, NULL, NULL, NULL};
              int16_t *byp_ptrs[4] = {byp0, NULL, NULL, NULL};
              int rc;
              memset(out0, 0, sizeof(out0));
              memset(byp0, 0, sizeof(byp0));
              rc = sse.process_fn(sse.handle, in_ptrs, NULL, out_ptrs, byp_ptrs,
                                  NULL, NULL);
              sse.fill = 0;
              if (rc == 0) {
                siri_mic_gate_process(&mic_gate, sse.in0, byp0, 256);
                for (uint32_t j = 0; j < 256; ++j) {
                  int32_t ax =
                      byp0[j] < 0 ? -(int32_t)byp0[j] : (int32_t)byp0[j];
                  if (ax > sse.max_out_peak)
                    sse.max_out_peak = ax;
                }
#if HOOK_WIRELESS
                if (opus_enc && opus_geom.rate == 16000 &&
                    opus_geom.frames > 0 && opus_geom.frames <= 1024) {
                  if (opus_fill + 256 <= 1024) {
                    memcpy(opus_in + opus_fill, byp0, 256 * sizeof(int16_t));
                    opus_fill += 256;
                  }
                  while (opus_fill >= opus_geom.frames) {
                    int enc_len = cp_audio_codec_encode(
                        opus_enc, opus_in, opus_geom.frames, tx_pkt + 12,
                        sizeof(tx_pkt) - 12);
                    opus_fill -= opus_geom.frames;
                    if (opus_fill > 0) {
                      memmove(opus_in, opus_in + opus_geom.frames,
                              opus_fill * sizeof(int16_t));
                    }
                    if (enc_len > 0) {
                      if (tx_pkts == 0) {
                        LOG_WARN(LOG_MODULE,
                                 "107 OutOfBandAVVC: first SSE+Opus tx in=%d "
                                 "opus=%d peaks=(%d,%d,%d) out_peak=%d",
                                 (int)r, enc_len, (int)p0, (int)p1, (int)p2,
                                 (int)sse.max_out_peak);
                      }
                      siri_oovc_send_rtp(peer_fd, &peer, peer_len, tx_pkt,
                                         (size_t)enc_len, opus_geom.frames,
                                         &rtp_seq, &rtp_ts, &tx_pkts, has_key,
                                         key, &send_nonce);
                    }
                  }
                } else
#endif
                {
                  uint32_t out_idx = 0;
                  for (uint32_t j = 0; j < 256; j += 2) {
                    int16_t x0 = byp0[j];
                    int16_t x1 = byp0[j + 1];
                    int16_t x2 = (j + 2 < 256) ? byp0[j + 2] : x1;
                    int16_t y0 = x0;
                    int16_t y1 = (int16_t)(((int32_t)x0 + 2 * (int32_t)x1) / 3);
                    int16_t y2 = (int16_t)((2 * (int32_t)x1 + (int32_t)x2) / 3);
                    siri_oovc_pack_sample(tx_pkt + 12 + out_idx * 2, y0, is_be);
                    siri_oovc_pack_sample(tx_pkt + 12 + (out_idx + 1) * 2, y1,
                                          is_be);
                    siri_oovc_pack_sample(tx_pkt + 12 + (out_idx + 2) * 2, y2,
                                          is_be);
                    out_idx += 3;
                  }
                  if (tx_pkts == 0) {
                    LOG_WARN(LOG_MODULE,
                             "107 OutOfBandAVVC: first SSE tx in=%d out=%u "
                             "peaks=(%d,%d,%d) out_peak=%d be=%d",
                             (int)r, (unsigned)(out_idx * 2), (int)p0, (int)p1,
                             (int)p2, (int)sse.max_out_peak, is_be);
                  }
                  siri_oovc_send_rtp(peer_fd, &peer, peer_len, tx_pkt,
                                     (size_t)(out_idx * 2), out_idx, &rtp_seq,
                                     &rtp_ts, &tx_pkts, has_key, key,
                                     &send_nonce);
                }
              }
            }
          }
        } else {
          uint32_t samples = in_frames / 2;
          if (samples > 384)
            samples = 384;
          for (uint32_t i = 0; i < samples; ++i) {
            int16_t f0[3], f1[3];
            int32_t boosted;
            memcpy(f0, sse_buf + (i * 2) * 6, 6);
            memcpy(f1, sse_buf + (i * 2 + 1) * 6, 6);
            boosted = (int32_t)f0[0] + (int32_t)f1[0];
            if (boosted > 32767)
              boosted = 32767;
            else if (boosted < -32768)
              boosted = -32768;
            siri_oovc_pack_sample(tx_pkt + 12 + i * 2, (int16_t)boosted, is_be);
          }
          if (tx_pkts == 0) {
            LOG_WARN(LOG_MODULE,
                     "107 OutOfBandAVVC: first fallback tx in=%d out=%u "
                     "peaks=(%d,%d,%d) pt=107 be=%d",
                     (int)r, (unsigned)(samples * 2), (int)p0, (int)p1, (int)p2,
                     is_be);
          }
          siri_oovc_send_rtp(peer_fd, &peer, peer_len, tx_pkt,
                             (size_t)(samples * 2), samples, &rtp_seq, &rtp_ts,
                             &tx_pkts, has_key, key, &send_nonce);
        }
      } else {
        (void)g_qsa.prepare(sse_pcm, SND_PCM_CHANNEL_CAPTURE);
      }
    } else {
      (void)poll(NULL, 0, 20);
    }
#else
    (void)peer_fd;
    (void)peer_len;
    (void)poll(NULL, 0, 20);
#endif
  }

#ifdef __QNXNTO__
#if HOOK_WIRELESS
  if (opus_enc)
    cp_audio_codec_destroy(opus_enc);
#endif
  siri_sse_destroy(&sse);
  if (sse_pcm) {
    (void)g_qsa.close_pcm(sse_pcm);
    pthread_mutex_lock(&g_lock);
    g_sse_pcm_open = 0;
    pthread_cond_broadcast(&g_call_cond);
    pthread_mutex_unlock(&g_lock);
  }
  LOG_WARN(LOG_MODULE,
           "107 OutOfBandAVVC: stopped tx_pkts=%u have_peer=%d "
           "max_peaks=(%d,%d,%d) sse_out_peak=%d zero=%u nonzero=%u",
           (unsigned)tx_pkts, have_peer, (int)max_peak0, (int)max_peak1,
           (int)max_peak2, (int)sse.max_out_peak, (unsigned)zero_reads,
           (unsigned)nonzero_reads);
#else
  LOG_WARN(LOG_MODULE, "107 OutOfBandAVVC: stopped tx_pkts=%u have_peer=%d",
           (unsigned)tx_pkts, have_peer);
#endif
  (void)tx_pkts;
  return NULL;
}

static void siri_stop_stream(siri_rtp_stream_t *st) {
  pthread_t th;
  int join = 0;
  int fd4 = -1, fd6 = -1;

  pthread_mutex_lock(&g_lock);
  if (st->active || st->has_thread) {
    st->stop = 1;
    fd4 = st->fd4;
    fd6 = st->fd6;
    st->fd4 = -1;
    st->fd6 = -1;
    join = st->has_thread;
    th = st->thread;
    st->has_thread = 0;
    st->active = 0;
  }
  pthread_mutex_unlock(&g_lock);

  if (fd4 >= 0) {
    shutdown(fd4, SHUT_RDWR);
    close(fd4);
  }
  if (fd6 >= 0) {
    shutdown(fd6, SHUT_RDWR);
    close(fd6);
  }
  if (join) {
    pthread_join(th, NULL);
  }
}

/* Bind an explicit PF-allowed UDP port (6010/6011/6020/6021/7070/7071, falling
 * back to ephemeral 0 only on host tests) on both AF_INET and AF_INET6 V6ONLY
 * so both wireless (uap0 IPv4) and wired (carplay0 IPv6 link-local) pass pf,
 * without colliding with stock Main audio (type 100) on 7070/7071. */
static int siri_open_udp_dual(int64_t stype, int *out_fd4, int *out_fd6,
                              uint16_t *out_port) {
  static const uint16_t ports_106[] = {6010, 6020, 7070, 0};
  static const uint16_t ports_107[] = {6011, 6021, 7071, 0};
  const uint16_t *cand =
      (stype == SIRI_STREAM_TYPE_AUX) ? ports_106 : ports_107;
  int i;

  *out_fd4 = -1;
  *out_fd6 = -1;
  *out_port = 0;

  for (i = 0; i < 4; ++i) {
    uint16_t port = cand[i];
    int fd4 = socket(AF_INET, SOCK_DGRAM, 0);
    int one = 1;
    struct sockaddr_in a4;
    socklen_t l4 = sizeof(a4);
    int fd6;

    if (fd4 < 0)
      continue;
    (void)setsockopt(fd4, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&a4, 0, sizeof(a4));
    a4.sin_family = AF_INET;
    a4.sin_addr.s_addr = htonl(INADDR_ANY);
    a4.sin_port = htons(port);
    if (bind(fd4, (struct sockaddr *)&a4, sizeof(a4)) != 0 ||
        getsockname(fd4, (struct sockaddr *)&a4, &l4) != 0) {
      close(fd4);
      continue;
    }
    port = ntohs(a4.sin_port);

    fd6 = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd6 >= 0) {
      int v6only = 1;
      (void)setsockopt(fd6, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
      if (setsockopt(fd6, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only)) ==
          0) {
        struct sockaddr_in6 a6;
        memset(&a6, 0, sizeof(a6));
        a6.sin6_family = AF_INET6;
        a6.sin6_addr = in6addr_any;
        a6.sin6_port = htons(port);
        if (bind(fd6, (struct sockaddr *)&a6, sizeof(a6)) != 0) {
          close(fd6);
          fd6 = -1;
        }
      } else {
        close(fd6);
        fd6 = -1;
      }
    }

    *out_fd4 = fd4;
    *out_fd6 = fd6;
    *out_port = port;
    return 0;
  }
  return -EADDRINUSE;
}

static int siri_start_stream(siri_rtp_stream_t *st, int64_t stype, uint32_t seq,
                             uint16_t remote_port, uint64_t audio_format,
                             int has_key, const uint8_t key[32],
                             void *(*thread_fn)(void *)) {
  int fd4 = -1, fd6 = -1;
  uint16_t port = 0;
  int rc;

  siri_stop_stream(st);

  rc = siri_open_udp_dual(stype, &fd4, &fd6, &port);
  if (rc != 0)
    return rc;

  pthread_mutex_lock(&g_lock);
  st->stop = 0;
  st->fd4 = fd4;
  st->fd6 = fd6;
  st->data_port = port;
  st->remote_port = remote_port;
  st->audio_format = audio_format;
  st->has_key = has_key ? 1 : 0;
  if (has_key && key)
    memcpy(st->key, key, 32);
  else
    memset(st->key, 0, 32);
  st->stream_id = ((int64_t)seq << 32) | stype;
  st->active = 1;
  if (pthread_create(&st->thread, NULL, thread_fn, st) == 0) {
    st->has_thread = 1;
  } else {
    st->active = 0;
    st->fd4 = -1;
    st->fd6 = -1;
    if (fd4 >= 0)
      close(fd4);
    if (fd6 >= 0)
      close(fd6);
    pthread_mutex_unlock(&g_lock);
    return -ENOMEM;
  }
  pthread_mutex_unlock(&g_lock);
  return 0;
}

static int siri_append_setup_stream_resp(void *response, int64_t stype,
                                         uint16_t data_port,
                                         int64_t stream_id) {
  void *k_streams = NULL;
  void *entry = NULL;
  void *merged = NULL;
  const void *existing;
  int ok = 0;

  if (!response)
    return 0;
  k_streams = g_cf.str(NULL, "streams", SIRI_CFENC_UTF8);
  entry = g_cf.dict_create(NULL, 0, g_cf.dict_key_cb, g_cf.dict_val_cb);
  merged = g_cf.arr_create(NULL, 0, g_cf.arr_cb);
  if (!k_streams || !entry || !merged)
    goto out;

  if (!cf_dict_set_int64(entry, "type", stype) ||
      !cf_dict_set_int64(entry, "dataPort", (int64_t)data_port) ||
      !cf_dict_set_int64(entry, "streamID", stream_id)) {
    goto out;
  }

  existing = g_cf.dict_get(response, k_streams);
  if (existing && g_cf.get_type_id(existing) == g_cf.array_type_id()) {
    long n = g_cf.arr_count(existing);
    long i;
    for (i = 0; i < n; ++i) {
      const void *elem = g_cf.arr_at(existing, i);
      if (elem)
        g_cf.arr_append(merged, elem);
    }
  }
  g_cf.arr_append(merged, entry);
  g_cf.dict_set(response, k_streams, merged);
  ok = 1;

out:
  if (merged)
    g_cf.release(merged);
  if (entry)
    g_cf.release(entry);
  if (k_streams)
    g_cf.release(k_streams);
  return ok;
}

static const void *resolve_first(const char *const *names) {
  int i;
  for (i = 0; names[i]; ++i) {
    void *p = dlsym(RTLD_DEFAULT, names[i]);
    if (p)
      return p;
  }
  return NULL;
}

static int siri_cf_init(void) {
  static const char *const arr_cb_names[] = {"kCFTypeArrayCallBacks",
                                             "kCFLArrayCallBacksCFLTypes",
                                             "kCFLTypeArrayCallBacks", NULL};
  static const char *const dict_key_cb_names[] = {
      "kCFTypeDictionaryKeyCallBacks", "kCFLDictionaryKeyCallBacksCFLTypes",
      NULL};
  static const char *const dict_val_cb_names[] = {
      "kCFTypeDictionaryValueCallBacks", "kCFLDictionaryValueCallBacksCFLTypes",
      NULL};
  static const char *const bool_false_names[] = {"kCFBooleanFalse",
                                                 "kCFLBooleanFalse", NULL};
  int ok;

  pthread_mutex_lock(&g_lock);
  if (!g_cf.ready) {
    const void *bool_sym;
    g_cf.str = (siri_cf_str_t)dlsym(RTLD_DEFAULT, "CFStringCreateWithCString");
    g_cf.get_cstr =
        (siri_cf_getcstr_t)dlsym(RTLD_DEFAULT, "CFStringGetCString");
    g_cf.release = (siri_cf_rel_t)dlsym(RTLD_DEFAULT, "CFRelease");
    g_cf.get_type_id = (siri_cf_typeid_fn_t)dlsym(RTLD_DEFAULT, "CFGetTypeID");
    g_cf.array_type_id =
        (siri_cf_get_typeid_t)dlsym(RTLD_DEFAULT, "CFArrayGetTypeID");
    g_cf.string_type_id =
        (siri_cf_get_typeid_t)dlsym(RTLD_DEFAULT, "CFStringGetTypeID");
    g_cf.dict_type_id =
        (siri_cf_get_typeid_t)dlsym(RTLD_DEFAULT, "CFDictionaryGetTypeID");
    g_cf.dict_create =
        (siri_cf_dict_create_t)dlsym(RTLD_DEFAULT, "CFDictionaryCreateMutable");
    g_cf.dict_get =
        (siri_cf_dict_get_t)dlsym(RTLD_DEFAULT, "CFDictionaryGetValue");
    g_cf.dict_set =
        (siri_cf_dict_set_t)dlsym(RTLD_DEFAULT, "CFDictionarySetValue");
    g_cf.dict_set_bool =
        (siri_cf_dict_set_bool_t)dlsym(RTLD_DEFAULT, "CFDictionarySetBoolean");
    g_cf.dict_set_int64 =
        (siri_cf_dict_set_int64_t)dlsym(RTLD_DEFAULT, "CFDictionarySetInt64");
    g_cf.dict_get_int64 =
        (siri_cf_dict_get_int64_t)dlsym(RTLD_DEFAULT, "CFDictionaryGetInt64");
    g_cf.arr_create =
        (siri_cf_arr_create_t)dlsym(RTLD_DEFAULT, "CFArrayCreateMutable");
    g_cf.arr_count =
        (siri_cf_arr_count_t)dlsym(RTLD_DEFAULT, "CFArrayGetCount");
    g_cf.arr_at =
        (siri_cf_arr_at_t)dlsym(RTLD_DEFAULT, "CFArrayGetValueAtIndex");
    g_cf.arr_append =
        (siri_cf_arr_append_t)dlsym(RTLD_DEFAULT, "CFArrayAppendValue");
    g_cf.arr_cb = resolve_first(arr_cb_names);
    g_cf.dict_key_cb = resolve_first(dict_key_cb_names);
    g_cf.dict_val_cb = resolve_first(dict_val_cb_names);
    bool_sym = resolve_first(bool_false_names);
    g_cf.bool_false = bool_sym ? *(const void *const *)bool_sym : NULL;

    g_cf.ready =
        (g_cf.str && g_cf.get_cstr && g_cf.release && g_cf.get_type_id &&
         g_cf.array_type_id && g_cf.string_type_id && g_cf.dict_create &&
         g_cf.dict_get && g_cf.dict_set && g_cf.arr_create && g_cf.arr_count &&
         g_cf.arr_at && g_cf.arr_append && g_cf.arr_cb && g_cf.dict_key_cb &&
         g_cf.dict_val_cb)
            ? 1
            : 0;
  }
  ok = g_cf.ready;
  pthread_mutex_unlock(&g_lock);
  return ok;
}

static int cf_array_contains_cstr(const void *arr, const char *needle) {
  long n, i;
  unsigned long arr_tid, str_tid;

  if (!arr || !needle)
    return 0;
  arr_tid = g_cf.array_type_id();
  if (g_cf.get_type_id(arr) != arr_tid)
    return 0;
  str_tid = g_cf.string_type_id();
  n = g_cf.arr_count(arr);
  for (i = 0; i < n; ++i) {
    const void *elem = g_cf.arr_at(arr, i);
    char buf[128];
    if (!elem || g_cf.get_type_id(elem) != str_tid)
      continue;
    if (g_cf.get_cstr(elem, buf, (long)sizeof(buf), SIRI_CFENC_UTF8) &&
        strcmp(buf, needle) == 0) {
      return 1;
    }
  }
  return 0;
}

static void cf_format_feature_list(const void *arr, char *out,
                                   size_t out_size) {
  long n, i;
  size_t pos = 0;
  unsigned long arr_tid, str_tid;

  if (!out || out_size == 0)
    return;
  out[0] = '\0';
  if (!arr) {
    safe_strcpy(out, "<null>", out_size);
    return;
  }
  arr_tid = g_cf.array_type_id();
  if (g_cf.get_type_id(arr) != arr_tid) {
    safe_strcpy(out, "<non-array>", out_size);
    return;
  }
  str_tid = g_cf.string_type_id();
  n = g_cf.arr_count(arr);
  for (i = 0; i < n; ++i) {
    const void *elem = g_cf.arr_at(arr, i);
    char buf[128];
    int written;
    if (!elem || g_cf.get_type_id(elem) != str_tid)
      continue;
    if (!g_cf.get_cstr(elem, buf, (long)sizeof(buf), SIRI_CFENC_UTF8))
      continue;
    written = snprintf(out + pos, out_size - pos, "%s%s", pos ? "," : "", buf);
    if (written < 0)
      break;
    if ((size_t)written >= out_size - pos) {
      pos = out_size - 1;
      break;
    }
    pos += (size_t)written;
  }
  if (pos == 0)
    safe_strcpy(out, "<empty>", out_size);
}

/* Copy-on-write append of `token` into dict[key] array, preserving all existing
 * elements and never mutating an existing array in place (altscreen_hook
 * retains its own extendedFeatures array across /info calls). */
static int cf_dict_array_merge_token(void *dict, const char *key_name,
                                     const char *token) {
  void *key = NULL;
  void *merged = NULL;
  void *tok = NULL;
  const void *existing;
  int ok = 0;

  if (!dict || !key_name || !token)
    return 0;
  key = g_cf.str(NULL, key_name, SIRI_CFENC_UTF8);
  if (!key)
    return 0;

  existing = g_cf.dict_get(dict, key);
  if (cf_array_contains_cstr(existing, token)) {
    g_cf.release(key);
    return 1;
  }

  merged = g_cf.arr_create(NULL, 0, g_cf.arr_cb);
  tok = g_cf.str(NULL, token, SIRI_CFENC_UTF8);
  if (merged && tok) {
    if (existing && g_cf.get_type_id(existing) == g_cf.array_type_id()) {
      long n = g_cf.arr_count(existing);
      long i;
      for (i = 0; i < n; ++i) {
        const void *elem = g_cf.arr_at(existing, i);
        if (elem)
          g_cf.arr_append(merged, elem);
      }
    }
    g_cf.arr_append(merged, tok);
    g_cf.dict_set(dict, key, merged);
    ok = 1;
  }

  if (tok)
    g_cf.release(tok);
  if (merged)
    g_cf.release(merged);
  g_cf.release(key);
  return ok;
}

static int cf_dict_set_false(void *dict, const char *key_name) {
  void *key;
  int ok = 0;

  if (!dict || !key_name)
    return 0;
  key = g_cf.str(NULL, key_name, SIRI_CFENC_UTF8);
  if (!key)
    return 0;

  if (g_cf.bool_false) {
    g_cf.dict_set(dict, key, g_cf.bool_false);
    ok = 1;
  } else if (g_cf.dict_set_bool) {
    ok = (g_cf.dict_set_bool(dict, key, 0) == 0);
  }

  g_cf.release(key);
  return ok;
}

static int cf_dict_set_int64(void *dict, const char *key_name, int64_t val) {
  void *key;
  if (!dict || !key_name || !g_cf.dict_set_int64)
    return 0;
  key = g_cf.str(NULL, key_name, SIRI_CFENC_UTF8);
  if (!key)
    return 0;
  g_cf.dict_set_int64(dict, key, val);
  g_cf.release(key);
  return 1;
}

static int cf_dict_set_cstr(void *dict, const char *key_name, const char *val) {
  void *key;
  void *v;
  if (!dict || !key_name || !val)
    return 0;
  key = g_cf.str(NULL, key_name, SIRI_CFENC_UTF8);
  v = g_cf.str(NULL, val, SIRI_CFENC_UTF8);
  if (key && v) {
    g_cf.dict_set(dict, key, v);
    g_cf.release(v);
    g_cf.release(key);
    return 1;
  }
  if (v)
    g_cf.release(v);
  if (key)
    g_cf.release(key);
  return 0;
}

static int cf_dict_get_int64_opt(const void *dict, const char *key_name,
                                 int64_t *out_val) {
  void *key;
  int32_t err = 0;
  int64_t val;

  if (!dict || !key_name || !out_val || !g_cf.dict_get_int64)
    return 0;
  key = g_cf.str(NULL, key_name, SIRI_CFENC_UTF8);
  if (!key)
    return 0;
  if (!g_cf.dict_get(dict, key)) {
    g_cf.release(key);
    return 0;
  }
  val = g_cf.dict_get_int64(dict, key, &err);
  g_cf.release(key);
  if (err != 0)
    return 0;
  *out_val = val;
  return 1;
}

static int cf_dict_get_cstr_opt(const void *dict, const char *key_name,
                                char *out_buf, size_t out_size) {
  void *key;
  const void *val;
  int ok = 0;

  if (!dict || !key_name || !out_buf || out_size == 0)
    return 0;
  out_buf[0] = '\0';
  key = g_cf.str(NULL, key_name, SIRI_CFENC_UTF8);
  if (!key)
    return 0;
  val = g_cf.dict_get(dict, key);
  g_cf.release(key);
  if (val && g_cf.get_type_id(val) == g_cf.string_type_id()) {
    ok = g_cf.get_cstr(val, out_buf, (long)out_size, SIRI_CFENC_UTF8) ? 1 : 0;
  }
  return ok;
}

static int cf_array_has_stream_type(const void *arr, int64_t stream_type) {
  long n, i;
  unsigned long arr_tid, dict_tid;

  if (!arr || !g_cf.dict_type_id || !g_cf.dict_get_int64)
    return 0;
  arr_tid = g_cf.array_type_id();
  if (g_cf.get_type_id(arr) != arr_tid)
    return 0;
  dict_tid = g_cf.dict_type_id();
  n = g_cf.arr_count(arr);
  for (i = 0; i < n; ++i) {
    const void *elem = g_cf.arr_at(arr, i);
    int64_t t = 0;
    if (!elem || g_cf.get_type_id(elem) != dict_tid)
      continue;
    if (cf_dict_get_int64_opt(elem, "type", &t) && t == stream_type) {
      return 1;
    }
  }
  return 0;
}

static void *siri_make_audio_format_entry(int64_t stream_type,
                                          const char *fmt_key,
                                          int64_t fmt_mask) {
  void *d = g_cf.dict_create(NULL, 0, g_cf.dict_key_cb, g_cf.dict_val_cb);
  if (!d)
    return NULL;
  if (!cf_dict_set_int64(d, "type", stream_type) ||
      !cf_dict_set_cstr(d, "audioType", SIRI_AUX_AUDIO_TYPE) ||
      !cf_dict_set_int64(d, fmt_key, fmt_mask)) {
    g_cf.release(d);
    return NULL;
  }
  return d;
}

static void *siri_make_audio_latency_entry(int64_t stream_type, int64_t in_us,
                                           int64_t out_us) {
  void *d = g_cf.dict_create(NULL, 0, g_cf.dict_key_cb, g_cf.dict_val_cb);
  if (!d)
    return NULL;
  if (!cf_dict_set_int64(d, "type", stream_type) ||
      !cf_dict_set_cstr(d, "audioType", SIRI_AUX_AUDIO_TYPE) ||
      !cf_dict_set_int64(d, "inputLatencyMicros", in_us) ||
      !cf_dict_set_int64(d, "outputLatencyMicros", out_us)) {
    g_cf.release(d);
    return NULL;
  }
  return d;
}

/* Copy-on-write merge of type 106 (AudioAux) and 107 (OutOfBandAVVCAudio)
 * entries into info["audioFormats"] and info["audioLatencies"]. */
static int siri_merge_aux_audio_info(void *info, const char *array_key,
                                     void *entry_106, void *entry_107) {
  void *key = NULL;
  void *merged = NULL;
  const void *existing;
  int has106, has107;
  int ok = 0;

  if (!info || !array_key)
    return 0;
  key = g_cf.str(NULL, array_key, SIRI_CFENC_UTF8);
  if (!key)
    return 0;

  existing = g_cf.dict_get(info, key);
  has106 = cf_array_has_stream_type(existing, SIRI_STREAM_TYPE_AUX);
  has107 = cf_array_has_stream_type(existing, SIRI_STREAM_TYPE_OOVC);
  if ((!entry_106 || has106) && (!entry_107 || has107)) {
    g_cf.release(key);
    return 1;
  }

  merged = g_cf.arr_create(NULL, 0, g_cf.arr_cb);
  if (merged) {
    if (existing && g_cf.get_type_id(existing) == g_cf.array_type_id()) {
      long n = g_cf.arr_count(existing);
      long i;
      for (i = 0; i < n; ++i) {
        const void *elem = g_cf.arr_at(existing, i);
        if (elem)
          g_cf.arr_append(merged, elem);
      }
    }
    if (entry_106 && !has106)
      g_cf.arr_append(merged, entry_106);
    if (entry_107 && !has107)
      g_cf.arr_append(merged, entry_107);
    g_cf.dict_set(info, key, merged);
    g_cf.release(merged);
    ok = 1;
  }

  g_cf.release(key);
  return ok;
}

/* ── AirPlay seams ───────────────────────────────────────────────────────── */

static void siri_mixable_on_server_info(void *session, void *info) {
  siri_mixable_mode_t mode;
  void *siri_dict = NULL;
  void *langs = NULL;
  void *k_info = NULL;
  void *k_langs = NULL;
  int dict_ok = 0;
  int ext_ok = 0;
  int fmt_ok = 0;
  int lat_ok = 0;

  (void)session;
  mode = siri_mixable_current_mode();
  if (mode == SIRI_MIXABLE_MODE_PROBE)
    return;
  if (!info || !siri_cf_init())
    return;

  /* iOS reads CFBooleanGetValue(info.enhancedSiriInfo[key]). Fail closed if
   * neither kCFBooleanFalse nor CFDictionarySetBoolean is available. */
  if (!g_cf.bool_false && !g_cf.dict_set_bool) {
    LOG_WARN(
        LOG_MODULE,
        "/info: cannot advertise enhancedSiriInfo (no CFBoolean false symbol)");
    return;
  }

  siri_dict = g_cf.dict_create(NULL, 0, g_cf.dict_key_cb, g_cf.dict_val_cb);
  langs = g_cf.arr_create(NULL, 0, g_cf.arr_cb);
  k_info = g_cf.str(NULL, "enhancedSiriInfo", SIRI_CFENC_UTF8);
  k_langs = g_cf.str(NULL, "voiceModelSupportedLanguages", SIRI_CFENC_UTF8);

  if (siri_dict && langs && k_info && k_langs &&
      cf_dict_set_false(siri_dict, "enhancedSiriVoice") &&
      cf_dict_set_false(siri_dict, "enhancedSiriNotMixable")) {
    g_cf.dict_set(siri_dict, k_langs, langs);
    g_cf.dict_set(info, k_info, siri_dict);
    dict_ok = 1;
  }

  if (k_langs)
    g_cf.release(k_langs);
  if (k_info)
    g_cf.release(k_info);
  if (langs)
    g_cf.release(langs);
  if (siri_dict)
    g_cf.release(siri_dict);

  if (dict_ok) {
    ext_ok = cf_dict_array_merge_token(info, "extendedFeatures",
                                       SIRI_ENHANCED_TOKEN);
  }

  /* When enhancedSiri is negotiated, iOS AirPlaySender's
   * APCarPlayAudioFormatsCreate requires type 106 (AudioAux) and type 107
   * (OutOfBandAVVCAudio) in /info audioFormats; if either is missing,
   * HasCarPlayAudioFormats becomes 0 and iOS skips ALL CarPlay audio streams.
   */
  if (dict_ok && g_cf.dict_set_int64 && g_cf.dict_get_int64 &&
      g_cf.dict_type_id) {
    void *fmt106 =
        siri_make_audio_format_entry(SIRI_STREAM_TYPE_AUX, "audioOutputFormats",
                                     SIRI_AUX_FORMAT_PCM_24K_MONO);
    void *fmt107 =
        siri_make_audio_format_entry(SIRI_STREAM_TYPE_OOVC, "audioInputFormats",
                                     SIRI_AUX_FORMAT_PCM_24K_MONO);
    if (fmt106 && fmt107) {
      fmt_ok = siri_merge_aux_audio_info(info, "audioFormats", fmt106, fmt107);
    }
    if (fmt107)
      g_cf.release(fmt107);
    if (fmt106)
      g_cf.release(fmt106);

    {
      void *lat106 = siri_make_audio_latency_entry(SIRI_STREAM_TYPE_AUX, 0,
                                                   SIRI_AUX_LATENCY_US);
      void *lat107 = siri_make_audio_latency_entry(SIRI_STREAM_TYPE_OOVC,
                                                   SIRI_AUX_LATENCY_US, 0);
      if (lat106 && lat107) {
        lat_ok =
            siri_merge_aux_audio_info(info, "audioLatencies", lat106, lat107);
      }
      if (lat107)
        g_cf.release(lat107);
      if (lat106)
        g_cf.release(lat106);
    }
  }

  LOG_WARN(LOG_MODULE,
           "/info: enhancedSiriInfo=%d extendedFeatures=%d auxFmt106_107=%d "
           "auxLat106_107=%d mode=%d",
           dict_ok, ext_ok, fmt_ok, lat_ok, (int)mode);
  (void)dict_ok;
  (void)ext_ok;
  (void)fmt_ok;
  (void)lat_ok;
}

static void siri_inspect_setup_streams(const void *request, uint32_t seq,
                                       int *out_has106, int *out_has107,
                                       uint16_t *out_port107,
                                       uint64_t *out_fmt106,
                                       uint64_t *out_fmt107, int log_entries) {
  void *k_streams;
  const void *streams;
  long n, i;
  unsigned long dict_tid;

  if (out_has106)
    *out_has106 = 0;
  if (out_has107)
    *out_has107 = 0;
  if (out_port107)
    *out_port107 = 0;
  if (out_fmt106)
    *out_fmt106 = 0;
  if (out_fmt107)
    *out_fmt107 = 0;
  (void)seq;
  if (!request || !g_cf.dict_type_id || !g_cf.dict_get_int64)
    return;

  k_streams = g_cf.str(NULL, "streams", SIRI_CFENC_UTF8);
  if (!k_streams)
    return;
  streams = g_cf.dict_get(request, k_streams);
  g_cf.release(k_streams);
  if (!streams || g_cf.get_type_id(streams) != g_cf.array_type_id())
    return;

  dict_tid = g_cf.dict_type_id();
  n = g_cf.arr_count(streams);
  for (i = 0; i < n; ++i) {
    const void *s = g_cf.arr_at(streams, i);
    int64_t stype = 0;
    int64_t req_dport = 0;
    if (!s || g_cf.get_type_id(s) != dict_tid)
      continue;
    if (!cf_dict_get_int64_opt(s, "type", &stype))
      continue;
    if (stype != SIRI_STREAM_TYPE_AUX && stype != SIRI_STREAM_TYPE_OOVC)
      continue;

    cf_dict_get_int64_opt(s, "dataPort", &req_dport);
    if (stype == SIRI_STREAM_TYPE_AUX) {
      int64_t afmt = 0;
      if (out_has106)
        *out_has106 = 1;
      if (out_fmt106 && cf_dict_get_int64_opt(s, "audioFormat", &afmt))
        *out_fmt106 = (uint64_t)afmt;
    }
    if (stype == SIRI_STREAM_TYPE_OOVC) {
      int64_t afmt = 0;
      if (out_has107)
        *out_has107 = 1;
      if (out_port107 && req_dport > 0 && req_dport <= 65535) {
        *out_port107 = (uint16_t)req_dport;
      }
      if (out_fmt107 && cf_dict_get_int64_opt(s, "audioFormat", &afmt))
        *out_fmt107 = (uint64_t)afmt;
    }

    if (log_entries) {
      char audio_type[64];
      int64_t afmt = 0, ct = 0, spf = 0, conn_id = 0, sr = 0, cport = 0;
      int has_shk = 0;
      void *k_shk = g_cf.str(NULL, "shk", SIRI_CFENC_UTF8);
      if (k_shk) {
        has_shk = (g_cf.dict_get(s, k_shk) != NULL);
        g_cf.release(k_shk);
      }
      if (!cf_dict_get_cstr_opt(s, "audioType", audio_type,
                                sizeof(audio_type))) {
        safe_strcpy(audio_type, "<none>", sizeof(audio_type));
      }
      cf_dict_get_int64_opt(s, "audioFormat", &afmt);
      cf_dict_get_int64_opt(s, "ct", &ct);
      cf_dict_get_int64_opt(s, "spf", &spf);
      cf_dict_get_int64_opt(s, "streamConnectionID", &conn_id);
      cf_dict_get_int64_opt(s, "sr", &sr);
      cf_dict_get_int64_opt(s, "controlPort", &cport);
      LOG_WARN(LOG_MODULE,
               "stream SETUP req seq=%u type=%lld audioType=%s "
               "audioFormat=0x%llx dport=%lld cport=%lld ct=%lld spf=%lld "
               "sr=%lld connID=%lld has_shk=%d",
               (unsigned)seq, (long long)stype, audio_type,
               (unsigned long long)afmt, (long long)req_dport, (long long)cport,
               (long long)ct, (long long)spf, (long long)sr, (long long)conn_id,
               has_shk);
      (void)audio_type;
      (void)afmt;
      (void)cport;
      (void)ct;
      (void)spf;
      (void)conn_id;
      (void)sr;
      (void)has_shk;
    }
  }
}

static void siri_mixable_on_setup_request(hook_setup_ctx_t *setup) {
  if (!setup || !setup->request || !siri_cf_init())
    return;
  siri_inspect_setup_streams(setup->request, setup->sequence, NULL, NULL, NULL,
                             NULL, NULL, 1);
}

static void siri_mixable_on_setup_response(hook_setup_ctx_t *setup) {
  siri_mixable_mode_t mode;
  void *k_features = NULL;
  const void *req_features = NULL;
  char feat_buf[256];
  int proposed;
  int negotiated = 0;
  int has106 = 0, has107 = 0;
  uint16_t port107 = 0;
  uint64_t fmt106 = 0, fmt107 = 0;

  if (!setup || !setup->request || !siri_cf_init())
    return;

  siri_inspect_setup_streams(setup->request, setup->sequence, &has106, &has107,
                             &port107, &fmt106, &fmt107, 0);
  if (has106 || has107) {
    if (setup->result == 0 && setup->response != NULL &&
        siri_mixable_current_mode() == SIRI_MIXABLE_MODE_NEGOTIATE) {
      if (has106) {
        int hk = 0;
        uint8_t k[32];
        memset(k, 0, sizeof(k));
#if HOOK_WIRELESS
        hk = (cp_media_aux_claim(setup->session, 106, k) == 0);
#endif
        if (siri_start_stream(&g_stream_106, SIRI_STREAM_TYPE_AUX,
                              setup->sequence, 0, fmt106, hk, k,
                              siri_aux_rx_thread) == 0) {
          (void)siri_append_setup_stream_resp(
              setup->response, SIRI_STREAM_TYPE_AUX, g_stream_106.data_port,
              g_stream_106.stream_id);
        }
      }
      if (has107) {
        int hk = 0;
        uint8_t k[32];
        memset(k, 0, sizeof(k));
#if HOOK_WIRELESS
        hk = (cp_media_aux_claim(setup->session, 107, k) == 0);
#endif
        if (siri_start_stream(&g_stream_107, SIRI_STREAM_TYPE_OOVC,
                              setup->sequence, port107, fmt107, hk, k,
                              siri_oovc_tx_thread) == 0) {
          (void)siri_append_setup_stream_resp(
              setup->response, SIRI_STREAM_TYPE_OOVC, g_stream_107.data_port,
              g_stream_107.stream_id);
        }
      }
    }
    {
      long resp_streams = -1;
      if (setup->response) {
        void *k_streams = g_cf.str(NULL, "streams", SIRI_CFENC_UTF8);
        if (k_streams) {
          const void *rs = g_cf.dict_get(setup->response, k_streams);
          if (rs && g_cf.get_type_id(rs) == g_cf.array_type_id()) {
            resp_streams = g_cf.arr_count(rs);
          }
          g_cf.release(k_streams);
        }
      }
      LOG_WARN(LOG_MODULE,
               "stream SETUP resp seq=%u has106=%d(port=%u) has107=%d(port=%u) "
               "result=%d resp_streams=%ld",
               (unsigned)setup->sequence, has106,
               (unsigned)(has106 ? g_stream_106.data_port : 0), has107,
               (unsigned)(has107 ? g_stream_107.data_port : 0), setup->result,
               resp_streams);
      (void)resp_streams;
    }
  }

  /* Only control SETUP carries request["features"]; media SETUPs do not. */
  k_features = g_cf.str(NULL, "features", SIRI_CFENC_UTF8);
  if (!k_features)
    return;
  req_features = g_cf.dict_get(setup->request, k_features);
  g_cf.release(k_features);
  if (!req_features)
    return;

  mode = siri_mixable_current_mode();
  proposed = cf_array_contains_cstr(req_features, SIRI_ENHANCED_TOKEN);
  cf_format_feature_list(req_features, feat_buf, sizeof(feat_buf));

  /* Always clear previous negotiation state on a new control SETUP. */
  pthread_mutex_lock(&g_lock);
  if (g_negotiated_session == setup->session)
    g_negotiated_session = NULL;
  pthread_mutex_unlock(&g_lock);

  if (mode == SIRI_MIXABLE_MODE_NEGOTIATE && proposed && setup->result == 0 &&
      setup->response != NULL) {
    negotiated = cf_dict_array_merge_token(setup->response, "enabledFeatures",
                                           SIRI_ENHANCED_TOKEN);
    if (negotiated) {
      pthread_mutex_lock(&g_lock);
      g_negotiated_session = setup->session;
      pthread_mutex_unlock(&g_lock);
    }
  }

  LOG_WARN(LOG_MODULE,
           "control SETUP seq=%u mode=%d enhancedSiri_proposed=%d "
           "negotiated=%d features=[%s]",
           (unsigned)setup->sequence, (int)mode, proposed, negotiated,
           feat_buf);
  (void)feat_buf;
  (void)proposed;
  (void)negotiated;
}

static void siri_mixable_on_teardown(void *session, void *request, int reason) {
  int cleared = 0;

  (void)reason;
  if (request != NULL) {
    int has106 = 0, has107 = 0;
    if (siri_cf_init()) {
      siri_inspect_setup_streams(request, 0, &has106, &has107, NULL, NULL, NULL,
                                 0);
    }
    if (has106)
      siri_stop_stream(&g_stream_106);
    if (has107)
      siri_stop_stream(&g_stream_107);
    return;
  }

  siri_stop_stream(&g_stream_106);
  siri_stop_stream(&g_stream_107);

  pthread_mutex_lock(&g_lock);
  if (!session || g_negotiated_session == session) {
    cleared = (g_negotiated_session != NULL);
    g_negotiated_session = NULL;
    g_has_last_peer = 0;
    g_last_peer_len = 0;
    g_aux_endian_known = 0;
    g_aux_is_be = 1;
  }
  pthread_mutex_unlock(&g_lock);

  if (cleared) {
    LOG_WARN(LOG_MODULE, "teardown: cleared enhancedSiri session=%p", session);
  }
}

#if HOOK_WIRELESS
static int siri_mixable_respond_ok(void *http, void *request) {
  typedef int (*init_fn)(void *, const char *, int, const char *);
  typedef int (*body_fn)(void *, const char *, const void *, size_t);
  typedef int (*field_fn)(void *, const char *, const char *, ...);
  typedef int (*scan_fn)(const void *, size_t, const char *, const char *, ...);
  typedef int (*send_fn)(void *);
  init_fn init = (init_fn)dlsym(RTLD_NEXT, "HTTPHeader_InitResponse");
  body_fn set_body = (body_fn)dlsym(RTLD_NEXT, "HTTPMessageSetBody");
  field_fn field = (field_fn)dlsym(RTLD_NEXT, "HTTPHeader_SetField");
  scan_fn scan = (scan_fn)dlsym(RTLD_NEXT, "HTTPScanFHeaderValue");
  send_fn send_response =
      (send_fn)dlsym(RTLD_NEXT, "HTTPConnectionSendResponse");
  void *response = cp210_ptr(http, CP210_CNX_RESPONSE);
  uint8_t *header = response ? ((uint8_t *)response + CP210_MSG_HEADER) : NULL;
  unsigned int seq;
  int err;

  if (!init || !set_body || !field || !scan || !send_response || !response ||
      !header) {
    return kBadReferenceErr;
  }
  err = init(header, "HTTP/1.1", 200, NULL);
  if (!err)
    err = set_body(response, "application/octet-stream", NULL, 0);
  if (!err)
    err = field(header, "Server", "%s", "AirTunes/210.81");
  if (!err && scan((uint8_t *)request + CP210_MSG_HEADER,
                   cp210_get(request, CP210_MSG_HEADER_LENGTH), "CSeq", "%u",
                   &seq) == 1) {
    err = field(header, "CSeq", "%u", seq);
  }
  return err ? err : send_response(http);
}

static int siri_mixable_on_http_request(void *connection, void *message,
                                        int *result) {
  const char *method;
  size_t method_len;
  const char *path;
  size_t path_len;
  const uint8_t *body;
  size_t body_len;
  int active;

  if (!connection || !message || !result)
    return 0;
  if (siri_mixable_current_mode() != SIRI_MIXABLE_MODE_NEGOTIATE)
    return 0;

  pthread_mutex_lock(&g_lock);
  active = (g_negotiated_session != NULL);
  pthread_mutex_unlock(&g_lock);
  if (!active)
    return 0;

  method = (const char *)cp210_ptr(message, CP210_MSG_METHOD_PTR);
  method_len = cp210_get(message, CP210_MSG_METHOD_LENGTH);
  path = (const char *)cp210_ptr(message, CP210_MSG_PATH_PTR);
  path_len = cp210_get(message, CP210_MSG_PATH_LENGTH);
  body = (const uint8_t *)cp210_ptr(message, CP210_MSG_BODY_PTR);
  body_len = cp210_get(message, CP210_MSG_BODY_OFFSET);

  if (!siri_mixable_match_zll_request(path, path_len, body, body_len)) {
    return 0;
  }

  {
    int dumped =
        siri_mixable_write_zll_dump(SIRI_ZLL_DUMP_PATH, body, body_len);
    LOG_WARN(LOG_MODULE,
             "http: captured enhancedSiri zll request method=%.*s path=%.*s "
             "body_len=%u dumped=%d path=%s",
             (int)(method_len < 32 ? method_len : 32), method ? method : "",
             (int)(path_len < 64 ? path_len : 64), path ? path : "",
             (unsigned)body_len, dumped, SIRI_ZLL_DUMP_PATH);
    (void)dumped;
  }

  *result = siri_mixable_respond_ok(connection, message);
  return 1;
}
#endif

const hook_module_def_t siri_mixable_module_def = {
    .name = "siri_mixable",
    .priority = HOOK_PRIORITY_LOW,
    .airplay =
        {
            .on_setup_request = siri_mixable_on_setup_request,
            .on_setup_response = siri_mixable_on_setup_response,
            .on_server_info = siri_mixable_on_server_info,
            .on_teardown = siri_mixable_on_teardown,
        },
#if HOOK_WIRELESS
    .http =
        {
            .on_request = siri_mixable_on_http_request,
        },
#endif
};
