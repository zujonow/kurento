/*
 * (C) Copyright 2013 Kurento (http://kurento.org/)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 */
#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <string.h>
#include "kmsbasertpendpoint.h"
#include "kmsbasertpsession.h"
#include "constants.h"

#include <stdlib.h>

#include "kms-core-enumtypes.h"
#include "kms-core-marshal.h"
#include "sdp_utils.h"
#include "sdpagent/kmssdpmediadirext.h"
#include "sdpagent/kmssdpulpfecext.h"
#include "sdpagent/kmssdpredundantext.h"
#include "sdpagent/kmssdprtpavpfmediahandler.h"
#include "kmsremb.h"
#include "kmsrefstruct.h"

#include <gst/rtp/gstrtpdefs.h>
#include <gst/rtp/gstrtpbuffer.h>
#include <gst/rtp/gstrtcpbuffer.h>
#include <gst/video/video-event.h>
#include "kmsbufferlacentymeta.h"
#include "kmsstats.h"

#include <glib/gstdio.h>
#include <gio/gio.h>

#define PLUGIN_NAME "basertpendpoint"

GST_DEBUG_CATEGORY_STATIC (kms_base_rtp_endpoint_debug);
#define GST_CAT_DEFAULT kms_base_rtp_endpoint_debug

#define kms_base_rtp_endpoint_parent_class parent_class

static const gchar *stats_files_dir = NULL;

static void
kms_i_rtp_session_manager_interface_init (KmsIRtpSessionManagerInterface *
    iface);

G_DEFINE_TYPE_WITH_CODE (KmsBaseRtpEndpoint, kms_base_rtp_endpoint,
    KMS_TYPE_BASE_SDP_ENDPOINT,
    G_IMPLEMENT_INTERFACE (KMS_TYPE_I_RTP_SESSION_MANAGER,
        kms_i_rtp_session_manager_interface_init)
    GST_DEBUG_CATEGORY_INIT (GST_CAT_DEFAULT, PLUGIN_NAME, 0, PLUGIN_NAME));

#define KMS_BASE_RTP_ENDPOINT_GET_PRIVATE(obj) (  \
  G_TYPE_INSTANCE_GET_PRIVATE (                   \
    (obj),                                        \
    KMS_TYPE_BASE_RTP_ENDPOINT,                   \
    KmsBaseRtpEndpointPrivate                     \
  )                                               \
)

#define JB_INITIAL_LATENCY 0
#define JB_READY_AUDIO_LATENCY 100
#define JB_READY_VIDEO_LATENCY 500

/* How long the attached SSRC must have been silent before a parked one is
 * allowed to take the receive branch back.
 *
 * It cannot be zero. When a remote switches SSRC, the old one still has packets
 * in flight and more held inside the jitterbuffer, and they go on arriving for
 * a while after the switch. Letting any of those reclaim the branch would tear
 * down and rebuild the depayloader on every single switchover, so the threshold
 * has to outlast the jitterbuffer for the media -- while staying short enough
 * that a genuine resume is not audible as a gap. */
#define BRANCH_TAKEOVER_SILENCE_AUDIO_MS 300  /* JB_READY_AUDIO_LATENCY is 100 */
#define BRANCH_TAKEOVER_SILENCE_VIDEO_MS 700  /* JB_READY_VIDEO_LATENCY is 500 */

/* Keyframe handling for the received video ("keyframe-mode").
 *
 * Every keyframe request bound for the remote sender -- packet loss turned into
 * GAP/DISCONT by the jitterbuffer, drop-until-keyframe, a PLI from a consumer
 * downstream -- reaches the video depayloader's sink pad as an upstream
 * GstForceKeyUnit event, and rtpbin turns it into RTCP PLI/FIR only if rtcp-fb
 * was negotiated. Senders that negotiate none, or ignore it (typical of SIP
 * video endpoints), leave the picture frozen until their next keyframe.
 *
 *   RTCP  (default) today's behaviour: RTCP only, nothing else is done.
 *   SMART           emit "keyframe-needed" when RTCP cannot work (no rtcp-fb)
 *                   or has proven not to (KEYFRAME_RTCP_MAX_MISSES requests in a
 *                   row with no keyframe within KEYFRAME_RTCP_TIMEOUT_US); in
 *                   the latter case RTCP requests to that SSRC stop for good.
 *   BOTH            emit "keyframe-needed" for every request, and let RTCP go
 *                   out as well.
 *
 * The application answers the signal through its own signalling (e.g. SIP INFO
 * picture_fast_update). Order matches the KeyFrameMode enum of the API. */
typedef enum
{
  KMS_KEYFRAME_MODE_RTCP = 0,
  KMS_KEYFRAME_MODE_SMART = 1,
  KMS_KEYFRAME_MODE_BOTH = 2,
} KmsKeyframeMode;

#define DEFAULT_KEYFRAME_MODE KMS_KEYFRAME_MODE_RTCP
#define KEYFRAME_NEEDED_MIN_INTERVAL_US (G_USEC_PER_SEC)
#define KEYFRAME_RTCP_TIMEOUT_US (2 * G_USEC_PER_SEC)
#define KEYFRAME_RTCP_MAX_MISSES 2

#define KEYFRAME_REASON_NO_RTCP_FB "NO_RTCP_FB"
#define KEYFRAME_REASON_RTCP_UNRESPONSIVE "RTCP_UNRESPONSIVE"
#define KEYFRAME_REASON_BOTH "BOTH"
#define RTCP_FB_CCM_FIR   SDP_MEDIA_RTCP_FB_CCM " " SDP_MEDIA_RTCP_FB_FIR
#define RTCP_FB_NACK_PLI  SDP_MEDIA_RTCP_FB_NACK " " SDP_MEDIA_RTCP_FB_PLI

#define DEFAULT_MIN_PORT 1024
#define DEFAULT_MAX_PORT 65535

#define PICTURE_ID_15_BIT 2

#define index_of(str,chr) ({  \
  gintptr __pos;              \
  gchar *__c;                 \
  __c = strchr (str, chr);    \
  __pos = __c - (str);        \
  __pos;                      \
})

typedef struct _KmsSSRCStats KmsSSRCStats;
struct _KmsSSRCStats
{
  guint ssrc;
  GstElement *jitter_buffer;
};

typedef struct _KmsRTPSessionStats KmsRTPSessionStats;
struct _KmsRTPSessionStats
{
  GObject *rtp_session;
  GstSDPDirection direction;
  GSList *ssrcs;                /* list of all jitter buffers associated to a ssrc */
};

typedef struct _KmsBaseRTPStats KmsBaseRTPStats;
struct _KmsBaseRTPStats
{
  gboolean enabled;
  GHashTable *rtp_stats;
  GSList *probes;
  /* End-to-end average stream stats */
  GHashTable *avg_e2e;          /* <"pad_name", StreamE2EAvgStat> */
};

typedef struct _ExtData
{
  KmsRefStruct ref;
  gint ulpfec_pt;
  gint red_pt;
} ExtData;

typedef struct _E2EProbeData
{
  gchar *id;
  StreamE2EAvgStat *stat;
} E2EProbeData;

static E2EProbeData *
e2e_probe_data_new ()
{
  E2EProbeData *data;

  data = g_slice_new0 (E2EProbeData);

  return data;
}

static void
e2e_probe_data_destroy (E2EProbeData *data)
{
  g_free (data->id);
  kms_stats_stream_e2e_avg_stat_unref (data->stat);

  g_slice_free (E2EProbeData, data);
}

/* RtpMediaConfig begin */

typedef struct _RtpMediaConfig
{
  KmsRefStruct ref;

  guint local_ssrc;
  guint ssrc;
  gboolean actived;
} RtpMediaConfig;

static void
rtp_media_config_destroy (RtpMediaConfig *config)
{
  g_slice_free (RtpMediaConfig, config);
}

void
rtp_media_config_unref (RtpMediaConfig *config)
{
  kms_ref_struct_unref (KMS_REF_STRUCT_CAST (config));
}

static RtpMediaConfig *
rtp_media_config_new ()
{
  RtpMediaConfig *config;

  config = g_slice_new0 (RtpMediaConfig);

  kms_ref_struct_init (KMS_REF_STRUCT_CAST (config),
      (GDestroyNotify) rtp_media_config_destroy);

  return config;
}

/* RtpMediaConfig end */

static void
ext_data_destroy (ExtData *edata)
{
  g_slice_free (ExtData, edata);
}

static ExtData *
ext_data_new ()
{
  ExtData *edata;

  edata = g_slice_new0 (ExtData);
  kms_ref_struct_init (KMS_REF_STRUCT_CAST (edata),
      (GDestroyNotify) ext_data_destroy);

  return edata;
}

/* RtpBin receive branches begin */

/* One branch per rtpbin "recv_rtp_src_<session>_<ssrc>_<pt>" pad.
 *
 * rtpbin creates one such pad per remote SSRC. A remote that changes its
 * SSRC mid-session (common with Asterisk, which does it on bridge joins and
 * transfers, without any accompanying signalling) therefore produces a
 * second pad for the same media. Only one branch at a time can feed the
 * single always-sink pad of the media's agnosticbin, so a new SSRC replaces
 * the previous branch instead of being left dangling: an unlinked rtpbin pad
 * makes upstream fail with GST_FLOW_NOT_LINKED, which kills the pipeline.
 */
typedef enum
{
  KMS_RECV_BRANCH_DEPAYLOADER,  /* depayloader -> agnosticbin; the linked one */
  KMS_RECV_BRANCH_DTMF,         /* fakesink, telephone-event */
  KMS_RECV_BRANCH_FAKE,         /* fakesink, no depayloader available */
} KmsRecvBranchType;

/* A detached branch is not finished with: its pad stays linked to nothing but a
 * probe, and if that SSRC starts sending again the branch is attached anew. So
 * "detached" means parked, not dead, and only pad-removed really ends it. */
typedef struct _KmsRecvBranch
{
  KmsRecvBranchType type;
  KmsMediaType media;
  guint session;                /* AUDIO_RTP_SESSION / VIDEO_RTP_SESSION */
  guint ssrc;                   /* parsed from the pad name; 0 if unknown */
  gchar *pad_name;              /* owned; also the hash table key */
  GstPad *rtpbin_pad;           /* owned ref */
  GstElement *element;          /* owned ref: depayloader or fakesink; NULL while
                                 * parked, as detaching disposes of it */
  GstCaps *caps;                /* owned; last caps seen on the pad */
  gboolean detached;            /* TRUE while parked, i.e. not in the pipeline */
  gboolean removed;             /* rtpbin released the pad; the branch is over */
  gulong probe_id;              /* branch probe; lives as long as the branch */

  /* Read and written by the branch probe, so they are atomic rather than
   * guarded by KMS_ELEMENT_LOCK, which the probe does not take: it runs on
   * rtpbin's streaming threads for every buffer. */
  gint drop;                    /* 1 while parked: the probe swallows data */
  gint revive_pending;          /* CAS latch; 1 once a revival is queued */

  /* The hash table holds one reference, the branch probe another (dropped by
   * its destroy notify) and a revival in flight a third, so that neither
   * pad-removed nor dispose can free the branch underneath a running probe
   * callback or revival. */
  gint refcount;

  /* Not reffed: a branch never outlives the endpoint that owns it, and taking a
   * reference here would keep the endpoint alive from its own private data. */
  KmsBaseRtpEndpoint *endpoint;
} KmsRecvBranch;

/* The element and type are left unset: kms_base_rtp_endpoint_attach_branch()
 * fills them in, both for the first attachment and for every revival. */
static KmsRecvBranch *
kms_recv_branch_new (KmsBaseRtpEndpoint *endpoint, KmsMediaType media,
    guint session, guint ssrc, GstPad *pad)
{
  KmsRecvBranch *branch = g_slice_new0 (KmsRecvBranch);

  branch->endpoint = endpoint;
  branch->media = media;
  branch->session = session;
  branch->ssrc = ssrc;
  branch->pad_name = g_strdup (GST_OBJECT_NAME (pad));
  branch->rtpbin_pad = gst_object_ref (pad);
  branch->detached = TRUE;      /* until attach_branch links it */
  branch->drop = 1;
  branch->refcount = 1;

  /* Not the zero value of the enum: until attach_branch has decided what this
   * pad carries, the branch must not look to the probe like a depayloader that
   * could claim the media. */
  branch->type = KMS_RECV_BRANCH_FAKE;

  return branch;
}

static KmsRecvBranch *
kms_recv_branch_ref (KmsRecvBranch *branch)
{
  g_atomic_int_inc (&branch->refcount);

  return branch;
}

/* Frees a branch nobody references any more. It must not change element state
 * nor touch the bin: it also runs from dispose(), where GstBin still owns the
 * elements and is about to tear them down itself. */
static void
kms_recv_branch_free (KmsRecvBranch *branch)
{
  g_clear_pointer (&branch->rtpbin_pad, gst_object_unref);
  g_clear_pointer (&branch->element, gst_object_unref);
  g_clear_pointer (&branch->caps, gst_caps_unref);
  g_free (branch->pad_name);

  g_slice_free (KmsRecvBranch, branch);
}

static gboolean
kms_recv_branch_free_idle (gpointer data)
{
  kms_recv_branch_free (data);

  return G_SOURCE_REMOVE;
}

static void
kms_recv_branch_unref (KmsRecvBranch *branch)
{
  if (branch == NULL || !g_atomic_int_dec_and_test (&branch->refcount)) {
    return;
  }

  kms_recv_branch_free (branch);
}

/* Destroy notify of the branch probe, which holds a reference of its own.
 *
 * gst_pad_remove_probe() does not wait for a callback that is running on a
 * streaming thread: it unhooks the probe and returns, and GStreamer calls this
 * only once that callback has returned. Freeing the branch right after removing
 * the probe -- as this code used to -- let a callback still running with RTP
 * flowing read and write freed memory, which corrupted the heap when
 * RtpEndpoints were released mid-stream (KMS aborting with "malloc(): unsorted
 * double linked list corrupted" after kms_base_rtp_endpoint_detach_branch).
 *
 * This can run with the pad's object lock held, on the streaming thread. If it
 * drops the last reference, the free (which unrefs that very pad) is deferred
 * to the main context rather than done here. */
static void
kms_recv_branch_probe_destroy (gpointer data)
{
  KmsRecvBranch *branch = data;

  if (!g_atomic_int_dec_and_test (&branch->refcount)) {
    return;
  }

  g_idle_add (kms_recv_branch_free_idle, branch);
}

/* Ends a branch for good: removes its probe and drops the owner's reference
 * (the hash table's, or the caller's after stealing it from the table). The
 * branch itself lives on until a running probe callback, or a revival in
 * flight, has let go of it. */
static void
kms_recv_branch_retire (KmsRecvBranch *branch)
{
  if (branch == NULL) {
    return;
  }

  if (branch->probe_id != 0 && branch->rtpbin_pad != NULL) {
    gst_pad_remove_probe (branch->rtpbin_pad, branch->probe_id);
    branch->probe_id = 0;
  }

  kms_recv_branch_unref (branch);
}

/* RtpBin receive branches end */

struct _KmsBaseRtpEndpointPrivate
{
  KmsBaseRtpSession *sess;

  GstElement *rtpbin;
  KmsMediaState media_state;
  GstSDPDirection offer_dir;

  gboolean support_fec;
  gboolean rtcp_mux;
  gboolean rtcp_nack;
  gboolean rtcp_remb;

  RtpMediaConfig *audio_config;
  RtpMediaConfig *video_config;

  /* RtpBin receive branches.
   * recv_branches: pad name (gchar*, owned by the branch) -> KmsRecvBranch*.
   * audio_recv/video_recv are non-owning pointers into it: the branch
   * currently feeding the corresponding agnosticbin, or NULL.
   * All three are protected by KMS_ELEMENT_LOCK. */
  GHashTable *recv_branches;
  KmsRecvBranch *audio_recv;
  KmsRecvBranch *video_recv;

  /* Monotonic milliseconds of the last buffer the *attached* branch carried,
   * per media. Atomic, and deliberately kept here rather than on the branch: it
   * lets a parked branch's probe answer "is the SSRC that replaced me still
   * sending?" with one atomic load, instead of chasing audio_recv/video_recv,
   * which would mean taking KMS_ELEMENT_LOCK on a streaming thread. */
  gint audio_recv_last_ms;
  gint video_recv_last_ms;

  /* Detached branches are disposed here. Never set an element to GST_STATE_NULL
   * from a streaming thread; see kms_base_rtp_endpoint_detach_branch(). */
  GThreadPool *remove_pool;

  /* Parked branches are brought back here, for the same reason: reviving one
   * builds a depayloader and links it, which must not happen on the streaming
   * thread that noticed the SSRC had resumed. Carries owned pad name strings,
   * never branch pointers; see kms_base_rtp_endpoint_revive_branch_async(). */
  GThreadPool *revive_pool;

  /* Keeps depayloader output PTS increasing across an SSRC change. */
  KmsPtsTracker *audio_pts;
  KmsPtsTracker *video_pts;

  guint min_video_recv_bw;
  guint min_video_send_bw;
  guint max_video_send_bw;

  /* Medias protected by ulpfec */
  KmsList *prot_medias;

  /* REMB */
  GstStructure *remb_params;
  KmsRembLocal *rl;
  KmsRembRemote *rm;

  /* Port range */
  guint min_port;
  guint max_port;

  /* RTP settings */
  guint mtu;

  /* RTP statistics */
  KmsBaseRTPStats stats;

  /* Timestamps */
  gssize init_stats;
  FILE *stats_file;

  /* "keyframe-mode"; a KmsKeyframeMode, atomic. Read when a video branch is
   * attached, so a change applies from the next SSRC on. */
  gint keyframe_mode;

  /* Throttles "keyframe-needed". Its own lock because it is taken from
   * streaming threads, where KMS_ELEMENT_LOCK must not be. */
  GMutex keyframe_mutex;
  gint64 last_keyframe_needed_us;
};

/* Signals and args */
enum
{
  MEDIA_START,
  MEDIA_STOP,
  MEDIA_STATE_CHANGED,
  GET_CONNECTION_STATE,
  CONNECTION_STATE_CHANGED,
  SIGNAL_REQUEST_LOCAL_KEY_FRAME,
  DTMF_EVENT_DETECTED,
  KEYFRAME_NEEDED,
  LAST_SIGNAL
};

static guint obj_signals[LAST_SIGNAL] = { 0 };

#define DEFAULT_OFFER_DIR    GST_SDP_DIRECTION_SENDRECV
#define DEFAULT_RTCP_MUX     FALSE
#define DEFAULT_RTCP_NACK    FALSE
#define DEFAULT_RTCP_REMB    FALSE
#define MIN_VIDEO_RECV_BW_DEFAULT 0
#define MIN_VIDEO_SEND_BW_DEFAULT 100   // kbps
#define MAX_VIDEO_SEND_BW_DEFAULT 500   // kbps
#define DEFAULT_MTU 1200        // Bytes

enum
{
  PROP_0,
  PROP_RTCP_MUX,
  PROP_RTCP_NACK,
  PROP_RTCP_REMB,
  PROP_MIN_VIDEO_RECV_BW,
  PROP_MIN_VIDEO_SEND_BW,
  PROP_MAX_VIDEO_SEND_BW,
  PROP_MEDIA_STATE,
  PROP_REMB_PARAMS,
  PROP_MIN_PORT,
  PROP_MAX_PORT,
  PROP_SUPPORT_FEC,
  PROP_OFFER_DIR,
  PROP_MTU,
  PROP_KEYFRAME_MODE,
  PROP_LAST
};

static gboolean
is_proto (const gchar *term, const gchar *opt, const gchar *proto)
{
  gchar *pattern;
  GRegex *regex;
  gboolean ret;

  pattern = g_strdup_printf ("(%s)?%s", opt, proto);
  regex = g_regex_new (pattern, 0, 0, NULL);
  ret = g_regex_match (regex, term, G_REGEX_MATCH_ANCHORED, NULL);
  g_regex_unref (regex);
  g_free (pattern);

  return ret;
}

/* RTP hdrext begin */

typedef struct _HdrExtData
{
  GstPad *pad;
  /* Useful to make buffers writable when needed. */
  gboolean add_hdr;
  gboolean set_time;
  gint abs_send_time_id;
} HdrExtData;

static HdrExtData *
hdr_ext_data_new (GstPad *pad, gboolean add_hdr, gboolean set_time,
    gint abs_send_time_id)
{
  HdrExtData *data;

  data = g_slice_new0 (HdrExtData);
  data->pad = pad;
  data->add_hdr = add_hdr;
  data->set_time = set_time;
  data->abs_send_time_id = abs_send_time_id;

  return data;
}

static void
hdr_ext_data_destroy (HdrExtData *data)
{
  g_slice_free (HdrExtData, data);
}

static void
hdr_ext_data_destroy_pointer (gpointer data)
{
  hdr_ext_data_destroy ((HdrExtData *) data);
}

static void
kms_base_rtp_endpoint_rtp_hdr_ext_set_time (guint8 *data)
{
  GstClockTime current_time, ms;
  guint value;

  current_time = kms_utils_get_time_nsecs ();
  ms = GST_TIME_AS_MSECONDS (current_time);
  value = (((ms << 18) / 1000) & 0x00ffffff);

  data[0] = (guint8) (value >> 16);
  data[1] = (guint8) (value >> 8);
  data[2] = (guint8) (value);
}

static void
kms_base_rtp_endpoint_add_rtp_hdr_ext (HdrExtData *data, GstBuffer *buffer)
{
  GstRTPBuffer rtp = { NULL, };
  guint8 id = data->abs_send_time_id;
  GstMapFlags map_flags;
  guint8 *time;
  guint size;

  if (data->add_hdr) {
    map_flags = GST_MAP_WRITE;
  } else {
    map_flags = GST_MAP_READ;
  }

  if (!gst_rtp_buffer_map (buffer, map_flags, &rtp)) {
    GST_WARNING_OBJECT (data->pad, "Can not map RTP buffer");
    return;
  }

  if (!gst_rtp_buffer_get_extension_onebyte_header (&rtp,
          id, 0, (gpointer) & time, &size)) {
    GST_TRACE_OBJECT (data->pad,
        "RTP hdrext abs-send-time with id '%d' not found", id);

    if (data->add_hdr) {
      GST_TRACE_OBJECT (data->pad, " Adding new one.");
    } else {
      GST_WARNING_OBJECT (data->pad, "Cannot add new one: not writable");
      goto end;
    }

    time = g_malloc0 (RTP_HDR_EXT_ABS_SEND_TIME_SIZE);
    if (data->set_time) {
      kms_base_rtp_endpoint_rtp_hdr_ext_set_time (time);
    }

    if (!gst_rtp_buffer_add_extension_onebyte_header (&rtp,
            id, time, RTP_HDR_EXT_ABS_SEND_TIME_SIZE)) {
      GST_WARNING_OBJECT (data->pad, "RTP hdrext abs-send-time not added");
    }

    g_free (time);
  } else if (data->set_time) {
    if (size != RTP_HDR_EXT_ABS_SEND_TIME_SIZE) {
      GST_WARNING_OBJECT (data->pad,
          "RTP hdrext abs-send-time size with id '%d' not matching", id);
    } else {
      GST_TRACE_OBJECT (data->pad,
          "RTP hdrext abs-send-time with id '%d' found. Update time.", id);
      kms_base_rtp_endpoint_rtp_hdr_ext_set_time (time);
    }
  }

end:
  gst_rtp_buffer_unmap (&rtp);
}

static gboolean
kms_base_rtp_endpoint_add_rtp_hdr_ext_bufflist (GstBuffer **buf, guint idx,
    HdrExtData *data)
{
  if (data->add_hdr) {
    *buf = gst_buffer_make_writable (*buf);
  }
  kms_base_rtp_endpoint_add_rtp_hdr_ext (data, *buf);

  return TRUE;
}

static GstPadProbeReturn
kms_base_rtp_endpoint_add_rtp_hdr_ext_probe (GstPad *pad,
    GstPadProbeInfo *info, gpointer gp)
{
  HdrExtData *data = (HdrExtData *) gp;

  if (GST_PAD_PROBE_INFO_TYPE (info) & GST_PAD_PROBE_TYPE_BUFFER) {
    GstBuffer *buffer = gst_pad_probe_info_get_buffer (info);

    if (data->add_hdr) {
      buffer = gst_buffer_make_writable (buffer);
    }
    kms_base_rtp_endpoint_add_rtp_hdr_ext (data, buffer);
    GST_PAD_PROBE_INFO_DATA (info) = buffer;
  } else if (GST_PAD_PROBE_INFO_TYPE (info) & GST_PAD_PROBE_TYPE_BUFFER_LIST) {
    GstBufferList *bufflist = gst_pad_probe_info_get_buffer_list (info);

    if (data->add_hdr) {
      bufflist = gst_buffer_list_make_writable (bufflist);
    }
    gst_buffer_list_foreach (bufflist,
        (GstBufferListFunc) kms_base_rtp_endpoint_add_rtp_hdr_ext_bufflist,
        data);

    GST_PAD_PROBE_INFO_DATA (info) = bufflist;
  }

  return GST_PAD_PROBE_OK;
}

static void
kms_base_rtp_endpoint_config_rtp_hdr_ext (KmsBaseRtpEndpoint *self,
    const GstSDPMedia *media, GstElement *payloader)
{
  HdrExtData *data;
  gint abs_send_time_id;
  GstPad *pad;

  abs_send_time_id = sdp_utils_get_abs_send_time_id (media);
  if (abs_send_time_id == -1) {
    GST_DEBUG_OBJECT (self, "abs-send-time-id not configured.");
    return;
  }

  pad = gst_element_get_static_pad (payloader, "src");
  if (pad == NULL) {
    GST_WARNING_OBJECT (self, "No RTP pad to configure hdrext probe.");
    return;
  }

  data = hdr_ext_data_new (pad, TRUE, FALSE, abs_send_time_id);

  GST_DEBUG_OBJECT (self,
      "Add probe for adding abs-send-time (id: %d, %" GST_PTR_FORMAT
      ").", abs_send_time_id, pad);
  gst_pad_add_probe (pad,
      GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST,
      kms_base_rtp_endpoint_add_rtp_hdr_ext_probe, data,
      hdr_ext_data_destroy_pointer);
  g_object_unref (pad);
}

/* RTP hdrext end */

/* Media handler management begin */

static GstSDPDirection
on_offer_media_direction (KmsSdpMediaDirectionExt *ext,
    KmsBaseRtpEndpoint *self)
{
  GstSDPDirection offer_dir;

  g_object_get (self, "offer-dir", &offer_dir, NULL);

  return offer_dir;
}

static GstSDPDirection
on_answer_media_direction (KmsSdpMediaDirectionExt *ext,
    GstSDPDirection dir, KmsBaseRtpEndpoint *self)
{
  // RFC3264 6.1
  switch (dir) {
    case GST_SDP_DIRECTION_SENDONLY:
      return GST_SDP_DIRECTION_RECVONLY;
    case GST_SDP_DIRECTION_RECVONLY:
      return GST_SDP_DIRECTION_SENDONLY;
    case GST_SDP_DIRECTION_SENDRECV:
      return GST_SDP_DIRECTION_SENDRECV;
    case GST_SDP_DIRECTION_INACTIVE:
      return GST_SDP_DIRECTION_INACTIVE;
    default:
      return GST_SDP_DIRECTION_SENDRECV;
  }
}

static gboolean
on_offered_ulp_fec_cb (KmsSdpUlpFecExt *ext, guint pt, guint clock_rate,
    gpointer user_data)
{
  ExtData *edata = user_data;

  edata->ulpfec_pt = pt;

  return TRUE;
}

static gboolean
on_offered_redundancy_cb (KmsSdpUlpFecExt *ext, guint pt, guint clock_rate,
    gpointer user_data)
{
  ExtData *edata = user_data;

  edata->red_pt = pt;

  return TRUE;
}

static void
kms_base_rtp_configure_extensions (KmsBaseRtpEndpoint *self,
    const gchar *media, KmsSdpMediaHandler *handler)
{
  KmsSdpMediaDirectionExt *mediadirext;
  KmsSdpUlpFecExt *ulpfecext;
  KmsSdpRedundantExt *redext;
  ExtData *edata;

  mediadirext = kms_sdp_media_direction_ext_new ();

  g_signal_connect (mediadirext, "on-offer-media-direction",
      G_CALLBACK (on_offer_media_direction), self);
  g_signal_connect (mediadirext, "on-answer-media-direction",
      G_CALLBACK (on_answer_media_direction), self);

  kms_sdp_media_handler_add_media_extension (handler,
      KMS_I_SDP_MEDIA_EXTENSION (mediadirext));

  if (!self->priv->support_fec) {
    return;
  }

  edata = ext_data_new ();
  kms_list_append (self->priv->prot_medias, g_strdup (media), edata);

  ulpfecext = kms_sdp_ulp_fec_ext_new ();
  redext = kms_sdp_redundant_ext_new ();

  g_signal_connect_data (redext, "on-offered-redundancy",
      G_CALLBACK (on_offered_redundancy_cb),
      kms_ref_struct_ref (KMS_REF_STRUCT_CAST (edata)),
      (GClosureNotify) kms_ref_struct_unref, 0);
  g_signal_connect_data (ulpfecext, "on-offered-ulp-fec",
      G_CALLBACK (on_offered_ulp_fec_cb),
      kms_ref_struct_ref (KMS_REF_STRUCT_CAST (edata)),
      (GClosureNotify) kms_ref_struct_unref, 0);

  kms_sdp_media_handler_add_media_extension (handler,
      KMS_I_SDP_MEDIA_EXTENSION (ulpfecext));
  kms_sdp_media_handler_add_media_extension (handler,
      KMS_I_SDP_MEDIA_EXTENSION (redext));
}

static void
kms_base_rtp_create_media_handler (KmsBaseSdpEndpoint *base_sdp,
    const gchar *media, KmsSdpMediaHandler **handler)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (base_sdp);

  KmsSdpRtpAvpMediaHandler *h_avp;
  GError *err = NULL;

  if (*handler == NULL) {
    /* Media not supported */
    return;
  }

  if (!KMS_IS_SDP_RTP_AVP_MEDIA_HANDLER (*handler)) {
    /* No further configuration required */
    return;
  }

  g_object_set (G_OBJECT (*handler), "rtcp-mux", self->priv->rtcp_mux, NULL);

  if (KMS_IS_SDP_RTP_AVPF_MEDIA_HANDLER (*handler)) {
    g_object_set (G_OBJECT (*handler),
        "nack", self->priv->rtcp_nack,
        "goog-remb", self->priv->rtcp_remb, NULL);
  }
  h_avp = KMS_SDP_RTP_AVP_MEDIA_HANDLER (*handler);
  kms_sdp_rtp_avp_media_handler_add_extmap (h_avp, RTP_HDR_EXT_ABS_SEND_TIME_ID,
      RTP_HDR_EXT_ABS_SEND_TIME_URI, &err);

  if (err != NULL) {
    GST_WARNING_OBJECT (base_sdp, "Cannot add extmap '%s'", err->message);
    g_error_free (err);
    err = NULL;
  }

  kms_base_rtp_configure_extensions (self, media, *handler);
}

/* Media handler management end */

typedef struct _ConnectPayloaderData
{
  KmsRefStruct ref;
  KmsBaseRtpEndpoint *self;
  GstElement *payloader;
  gboolean connected_flag;
  KmsElementPadType type;
} ConnectPayloaderData;

static void
connect_payloader_data_destroy (gpointer data)
{
  g_slice_free (ConnectPayloaderData, data);
}

static ConnectPayloaderData *
connect_payloader_data_new (KmsBaseRtpEndpoint *self, GstElement *payloader,
    KmsElementPadType type)
{
  ConnectPayloaderData *data;

  data = g_slice_new0 (ConnectPayloaderData);

  kms_ref_struct_init (KMS_REF_STRUCT_CAST (data),
      (GDestroyNotify) connect_payloader_data_destroy);

  data->self = self;
  data->payloader = payloader;
  data->type = type;

  return data;
}

static KmsSSRCStats *
ssrc_stats_new (guint ssrc, GstElement *jitter_buffer)
{
  KmsSSRCStats *stats;

  stats = g_slice_new0 (KmsSSRCStats);

  stats->jitter_buffer = gst_object_ref (jitter_buffer);
  stats->ssrc = ssrc;

  return stats;
}

static void
ssrc_stats_destroy (KmsSSRCStats *stats)
{
  g_clear_object (&stats->jitter_buffer);
  g_slice_free (KmsSSRCStats, stats);
}

static KmsRTPSessionStats *
rtp_session_stats_new (GObject *rtp_session, GstSDPDirection direction)
{
  KmsRTPSessionStats *stats;

  stats = g_slice_new0 (KmsRTPSessionStats);
  stats->rtp_session = g_object_ref (rtp_session);
  stats->direction = direction;

  return stats;
}

static void
rtp_session_stats_destroy (KmsRTPSessionStats *stats)
{
  if (stats->ssrcs != NULL) {
    g_slist_free_full (stats->ssrcs, (GDestroyNotify) ssrc_stats_destroy);
  }

  g_clear_object (&stats->rtp_session);

  g_slice_free (KmsRTPSessionStats, stats);
}

static gboolean
kms_base_rtp_endpoint_is_video_rtcp_nack (KmsBaseRtpEndpoint *self)
{
  KmsBaseSdpEndpoint *base_endpoint = KMS_BASE_SDP_ENDPOINT (self);
  const GstSDPMessage *sdp =
      kms_base_sdp_endpoint_get_first_negotiated_sdp (base_endpoint);
  guint i, len;

  if (sdp == NULL) {
    GST_WARNING_OBJECT (self, "Negotiated session not set");
    return FALSE;
  }

  len = gst_sdp_message_medias_len (sdp);

  for (i = 0; i < len; i++) {
    const GstSDPMedia *media = gst_sdp_message_get_media (sdp, i);
    const gchar *media_str = gst_sdp_media_get_media (media);

    if (g_strcmp0 (VIDEO_STREAM_NAME, media_str) == 0) {
      return sdp_utils_media_has_rtcp_nack (media);
    }
  }

  return FALSE;
}

/* Configure media SDP begin */
static GObject *
kms_base_rtp_endpoint_create_rtp_session (KmsBaseRtpEndpoint *self,
    guint session_id, const gchar *rtpbin_pad_name, GstRTPProfile rtp_profile,
    GstSDPDirection direction)
{
  GstElement *rtpbin = self->priv->rtpbin;
  KmsRTPSessionStats *rtp_stats;
  GObject *rtpsession;
  GstPad *pad;

  /* Create RtpSession requesting the pad */
  pad = gst_element_request_pad_simple (rtpbin, rtpbin_pad_name);
  g_object_unref (pad);

  g_signal_emit_by_name (rtpbin, "get-internal-session", session_id,
      &rtpsession);
  if (rtpsession == NULL) {
    return NULL;
  }

  KMS_ELEMENT_LOCK (self);

  rtp_stats =
      g_hash_table_lookup (self->priv->stats.rtp_stats,
      GUINT_TO_POINTER (session_id));

  if (rtp_stats == NULL) {
    rtp_stats = rtp_session_stats_new (rtpsession, direction);
    g_hash_table_insert (self->priv->stats.rtp_stats,
        GUINT_TO_POINTER (session_id), rtp_stats);
  } else {
    GST_WARNING_OBJECT (self, "Session %u already created", session_id);
  }

  KMS_ELEMENT_UNLOCK (self);

  g_object_set (rtpsession, "rtp-profile", rtp_profile, NULL);

  return rtpsession;
}

static GstRTPProfile
kms_base_rtp_endpoint_media_proto_to_rtp_profile (KmsBaseRtpEndpoint *self,
    const gchar *proto)
{
  if (g_strcmp0 (proto, "RTP/AVP") == 0) {
    return GST_RTP_PROFILE_AVP;
  } else if (g_strcmp0 (proto, "RTP/AVPF") == 0) {
    return GST_RTP_PROFILE_AVPF;
  } else if (g_strcmp0 (proto, "RTP/SAVP") == 0) {
    return GST_RTP_PROFILE_SAVP;
  } else if (is_proto (proto, "UDP/TLS/", "RTP/SAVPF")) {
    return GST_RTP_PROFILE_SAVPF;
  } else {
    GST_WARNING_OBJECT (self, "Unknown protocol '%s'", proto);
    return GST_RTP_PROFILE_UNKNOWN;
  }
}

static gboolean
kms_base_rtp_endpoint_configure_rtp_media (KmsBaseRtpEndpoint *self,
    KmsBaseRtpSession *base_rtp_sess, GstSDPMedia *media)
{
  const gchar *proto_str = gst_sdp_media_get_proto (media);
  const gchar *media_str = gst_sdp_media_get_media (media);
  const gchar *rtpbin_pad_name = NULL;
  GstSDPDirection dir;
  guint session_id;
  GObject *rtpsession;
  GstStructure *sdes = NULL;
  const gchar *cname;
  guint ssrc;
  gchar *str;

  if (!kms_utils_contains_proto (proto_str, "RTP")) {
    GST_DEBUG_OBJECT (self, "'%s' protocol not need RTP session", proto_str);
    return TRUE;
  }

  /* TODO: think about this when multiple audio/video medias */
  if (g_strcmp0 (AUDIO_STREAM_NAME, media_str) == 0) {
    rtpbin_pad_name = AUDIO_RTPBIN_SEND_RTP_SINK;
    session_id = AUDIO_RTP_SESSION;
  } else if (g_strcmp0 (VIDEO_STREAM_NAME, media_str) == 0) {
    rtpbin_pad_name = VIDEO_RTPBIN_SEND_RTP_SINK;
    session_id = VIDEO_RTP_SESSION;
  } else {
    GST_WARNING_OBJECT (self, "Media '%s' not supported", media_str);
    return FALSE;
  }

  dir = sdp_utils_media_config_get_direction (media);

  rtpsession = kms_base_rtp_endpoint_create_rtp_session (self, session_id,
      rtpbin_pad_name,
      kms_base_rtp_endpoint_media_proto_to_rtp_profile (self, proto_str), dir);
  if (rtpsession == NULL) {
    GST_WARNING_OBJECT (self,
        "Cannot create RTP Session'%" G_GUINT32_FORMAT "'", session_id);
    return FALSE;
  }

  g_object_get (self->priv->rtpbin, "sdes", &sdes, NULL);
  cname = gst_structure_get_string (sdes, "cname");
  g_object_get (rtpsession, "internal-ssrc", &ssrc, NULL);
  /* HACK: force this SSRC in the payloader. */
  g_object_set (rtpsession, "internal-ssrc", ssrc, NULL);
  g_object_unref (rtpsession);

  str = g_strdup_printf ("%" G_GUINT32_FORMAT " cname:%s", ssrc, cname);
  gst_sdp_media_add_attribute (media, "ssrc", str);
  g_free (str);
  gst_structure_free (sdes);

  if (session_id == AUDIO_RTP_SESSION) {
    self->priv->audio_config->local_ssrc = ssrc;
    base_rtp_sess->local_audio_ssrc = ssrc;
  } else if (session_id == VIDEO_RTP_SESSION) {
    self->priv->video_config->local_ssrc = ssrc;
    base_rtp_sess->local_video_ssrc = ssrc;
  }

  return TRUE;
}

static gboolean
kms_base_rtp_endpoint_configure_media (KmsBaseSdpEndpoint *base_sdp_endpoint,
    KmsSdpSession *sess, KmsSdpMediaHandler *handler, GstSDPMedia *media)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (base_sdp_endpoint);
  KmsBaseRtpSession *base_rtp_sess = KMS_BASE_RTP_SESSION (sess);
  KmsIRtpConnection *conn;

  conn = kms_base_rtp_session_create_connection (base_rtp_sess, handler, media,
      self->priv->min_port, self->priv->max_port);

  if (conn == NULL) {
    GST_ERROR_OBJECT (self, "Connection could not be created for media: %s",
        gst_sdp_media_get_media (media));
    return FALSE;
  }

  return kms_base_rtp_endpoint_configure_rtp_media (self, base_rtp_sess, media);
}

/* Configure media SDP end */

/* Start Transport Send begin */

static GstPad *
kms_base_rtp_endpoint_request_rtp_sink (KmsIRtpSessionManager *manager,
    KmsBaseRtpSession *sess, const GstSDPMedia *media)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (manager);
  const gchar *media_str = media ? gst_sdp_media_get_media (media) : NULL;
  GstPad *pad;

  if (g_strcmp0 (AUDIO_STREAM_NAME, media_str) == 0) {
    pad = gst_element_get_static_pad (self->priv->rtpbin,
        AUDIO_RTPBIN_RECV_RTP_SINK);
    if (pad == NULL) {
      pad = gst_element_request_pad_simple (self->priv->rtpbin,
          AUDIO_RTPBIN_RECV_RTP_SINK);
    }
  } else if (g_strcmp0 (VIDEO_STREAM_NAME, media_str) == 0) {
    pad = gst_element_get_static_pad (self->priv->rtpbin,
        VIDEO_RTPBIN_RECV_RTP_SINK);
    if (pad == NULL) {
      pad = gst_element_request_pad_simple (self->priv->rtpbin,
          VIDEO_RTPBIN_RECV_RTP_SINK);
    }
  } else {
    GST_WARNING_OBJECT (self, "Discarding all RTP from unknown media: '%s'",
        GST_STR_NULL (media_str));

    GstElement *fakesink =
        kms_utils_element_factory_make ("fakesink", PLUGIN_NAME);
    g_object_set (fakesink, "async", FALSE, "sync", FALSE, NULL);
    gst_bin_add (GST_BIN (self), fakesink);
    gst_element_sync_state_with_parent (fakesink);
    pad = gst_element_get_static_pad (fakesink, "sink");
  }

  return pad;
}

static GstPad *
kms_base_rtp_endpoint_request_rtp_src (KmsIRtpSessionManager *manager,
    KmsBaseRtpSession *sess, const GstSDPMedia *media)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (manager);
  const gchar *media_str = gst_sdp_media_get_media (media);
  GstPad *pad;

  if (g_strcmp0 (AUDIO_STREAM_NAME, media_str) == 0) {
    pad = gst_element_get_static_pad (self->priv->rtpbin,
        AUDIO_RTPBIN_SEND_RTP_SRC);
  } else if (g_strcmp0 (VIDEO_STREAM_NAME, media_str) == 0) {
    gint abs_send_time_id;

    pad = gst_element_get_static_pad (self->priv->rtpbin,
        VIDEO_RTPBIN_SEND_RTP_SRC);

    kms_utils_drop_until_keyframe (pad, TRUE);

    /* TODO: check if needed for audio */
    abs_send_time_id = sdp_utils_get_abs_send_time_id (media);
    if (abs_send_time_id != -1) {
      HdrExtData *data = hdr_ext_data_new (pad, FALSE, TRUE, abs_send_time_id);

      GST_DEBUG_OBJECT (self,
          "Add probe for updating abs-send-time (id: %d, %" GST_PTR_FORMAT ").",
          abs_send_time_id, pad);
      gst_pad_add_probe (pad,
          GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST,
          kms_base_rtp_endpoint_add_rtp_hdr_ext_probe, data,
          hdr_ext_data_destroy_pointer);
    }
  } else {
    GST_ERROR_OBJECT (self, "'%s' not valid", media_str);
    return NULL;
  }

  return pad;
}

static GstPad *
kms_base_rtp_endpoint_request_rtcp_sink (KmsIRtpSessionManager *manager,
    KmsBaseRtpSession *sess, const GstSDPMedia *media)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (manager);
  const gchar *media_str = media ? gst_sdp_media_get_media (media) : NULL;

  gchar *pad_name = NULL;

  if (g_strcmp0 (AUDIO_STREAM_NAME, media_str) == 0) {
    pad_name = g_strdup (AUDIO_RTPBIN_RECV_RTCP_SINK);
  } else if (g_strcmp0 (VIDEO_STREAM_NAME, media_str) == 0) {
    pad_name = g_strdup (VIDEO_RTPBIN_RECV_RTCP_SINK);
  } else {
    GST_WARNING_OBJECT (self, "Discarding all RTCP from unknown media: '%s'",
        GST_STR_NULL (media_str));

    GstElement *fakesink =
        kms_utils_element_factory_make ("fakesink", PLUGIN_NAME);
    g_object_set (fakesink, "async", FALSE, "sync", FALSE, NULL);
    gst_bin_add (GST_BIN (self), fakesink);
    gst_element_sync_state_with_parent (fakesink);
    return gst_element_get_static_pad (fakesink, "sink");
  }

  GstPad *rtpbin_sink =
      gst_element_get_static_pad (self->priv->rtpbin, pad_name);
  if (rtpbin_sink == NULL) {
    // Make a new sink pad on the GstBin, and a funnel for it. This allows
    // multiple upstream elements to push RTCP packets to the same RTCP sink.
    rtpbin_sink = gst_element_request_pad_simple (self->priv->rtpbin, pad_name);

    GstElement *funnel = gst_element_factory_make ("funnel", NULL);

    gst_bin_add (GST_BIN (manager), funnel);
    gst_element_sync_state_with_parent_target_state (funnel);

    GstPad *funnel_src = gst_element_get_static_pad (funnel, "src");

    gst_pad_link (funnel_src, rtpbin_sink);

    g_object_unref (funnel_src);
  }

  GstPad *funnel_src = gst_pad_get_peer (rtpbin_sink);
  GstElement *funnel = gst_pad_get_parent_element (funnel_src);
  GstPad *funnel_sink = gst_element_request_pad_simple (funnel, "sink_%u");

  g_object_unref (funnel);
  g_object_unref (funnel_src);
  g_object_unref (rtpbin_sink);
  g_free (pad_name);

  return funnel_sink;
}

static GstPad *
kms_base_rtp_endpoint_request_rtcp_src (KmsIRtpSessionManager *manager,
    KmsBaseRtpSession *sess, const GstSDPMedia *media)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (manager);
  const gchar *media_str = gst_sdp_media_get_media (media);
  GstPad *pad;

  if (g_strcmp0 (AUDIO_STREAM_NAME, media_str) == 0) {
    pad = gst_element_request_pad_simple (self->priv->rtpbin,
        AUDIO_RTPBIN_SEND_RTCP_SRC);
  } else if (g_strcmp0 (VIDEO_STREAM_NAME, media_str) == 0) {
    pad = gst_element_request_pad_simple (self->priv->rtpbin,
        VIDEO_RTPBIN_SEND_RTCP_SRC);
  } else {
    GST_ERROR_OBJECT (self, "'%s' not valid", media_str);
    return NULL;
  }

  return pad;
}

static KmsConnectionState
kms_base_rtp_endpoint_get_connection_state (KmsBaseRtpEndpoint *self,
    const gchar *sess_id)
{
  KmsBaseSdpEndpoint *base_endpoint = KMS_BASE_SDP_ENDPOINT (self);
  GHashTable *sessions;
  KmsBaseRtpSession *sess;
  KmsConnectionState ret = KMS_CONNECTION_STATE_DISCONNECTED;

  KMS_ELEMENT_LOCK (self);

  sessions = kms_base_sdp_endpoint_get_sessions (base_endpoint);
  sess = g_hash_table_lookup (sessions, sess_id);
  if (sess == NULL) {
    GST_WARNING_OBJECT (self, "There is not session '%s'", sess_id);
    goto end;
  }

  g_object_get (sess, "connection-state", &ret, NULL);

end:
  KMS_ELEMENT_UNLOCK (self);

  return ret;
}

static void
kms_base_rtp_endpoint_create_remb_manager (KmsBaseRtpEndpoint *self,
    KmsBaseRtpSession *sess)
{
  GstPad *pad;

  if (self->priv->rl != NULL) {
    /* TODO: support more than one media with REMB */
    GST_WARNING_OBJECT (self, "Only support for one media with REMB");

    typedef struct
    {
      void *p;
      guint ssrc;
    } Dummy;                    // Same as KmsRlRemoteSession
    Dummy *rlrs = g_slist_nth_data (self->priv->rl->remote_sessions, 0);

    GST_WARNING_OBJECT (self, "REMB is already in use for remote video SSRC %u",
        rlrs->ssrc);
    return;
  }

  KmsSdpSession *base_sess = KMS_SDP_SESSION (sess);
  guint id = base_sess->id;
  gchar *id_str = base_sess->id_str;
  guint32 remote_video_ssrc = sess->remote_video_ssrc;

  GST_INFO_OBJECT (self,
      "Creating REMB for session ID %u (%s) and remote video SSRC %u", id,
      id_str, remote_video_ssrc);

  GObject *rtpsession =
      kms_base_rtp_endpoint_get_internal_session (KMS_BASE_RTP_ENDPOINT (self),
      VIDEO_RTP_SESSION);

  if (rtpsession == NULL) {
    return;
  }

  // Decrease minimum interval between RTCP packets,
  // for better reaction times in case of bad network
  GST_INFO_OBJECT (self, "REMB: Set RTCP min interval to %d ms",
      RTCP_MIN_INTERVAL);
  g_object_set (rtpsession, "rtcp-min-interval",
      RTCP_MIN_INTERVAL * GST_MSECOND, NULL);

  guint max_recv_bw;

  g_object_get (self, "max-video-recv-bandwidth", &max_recv_bw, NULL);
  self->priv->rl = kms_remb_local_create (rtpsession,
      self->priv->min_video_recv_bw, max_recv_bw);
  kms_remb_local_add_remote_session (self->priv->rl, rtpsession,
      sess->remote_video_ssrc);

  pad = gst_element_get_static_pad (self->priv->rtpbin,
      VIDEO_RTPBIN_SEND_RTP_SINK);
  self->priv->rm =
      kms_remb_remote_create (rtpsession, self->priv->video_config->local_ssrc,
      self->priv->min_video_send_bw, self->priv->max_video_send_bw, pad);
  g_object_unref (pad);
  g_object_unref (rtpsession);

  if (self->priv->remb_params != NULL) {
    kms_remb_local_set_params (self->priv->rl, self->priv->remb_params);
    kms_remb_remote_set_params (self->priv->rm, self->priv->remb_params);
  }

  GST_DEBUG_OBJECT (self, "REMB managers added");
}

static void
kms_base_rtp_endpoint_start_transport_send (KmsBaseSdpEndpoint
    *base_sdp_endpoint, KmsSdpSession *sess, gboolean offerer)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (base_sdp_endpoint);
  KmsBaseRtpSession *base_rtp_sess = KMS_BASE_RTP_SESSION (sess);

  kms_base_rtp_session_start_transport_send (base_rtp_sess, offerer);

  guint len = gst_sdp_message_medias_len (sess->neg_sdp);

  for (guint i = 0; i < len; i++) {
    const GstSDPMedia *media = gst_sdp_message_get_media (sess->neg_sdp, i);

    if (sdp_utils_media_has_remb (media)) {
      const gchar *media_str = gst_sdp_media_get_media (media);

      GST_INFO_OBJECT (self, "Media '%s' has REMB", media_str);
      kms_base_rtp_endpoint_create_remb_manager (self, base_rtp_sess);
    }
  }
}

/* Start Transport Send end */

static gboolean
kms_base_rtp_endpoint_request_local_key_frame (KmsBaseRtpEndpoint *self)
{
  GstPad *pad;
  GstEvent *event;
  gboolean ret;

  GST_DEBUG_OBJECT (self, "Forcing a new keyframe request");

  pad = gst_element_get_static_pad (self->priv->rtpbin,
      VIDEO_RTPBIN_SEND_RTP_SRC);
  if (pad == NULL) {
    GST_WARNING_OBJECT (self,
        "Keyframe request failed: No output configured (must be requested from a subscriber element)");
    return FALSE;
  }

  event = gst_video_event_new_upstream_force_key_unit (GST_CLOCK_TIME_NONE,
      TRUE, 0);
  ret = gst_pad_send_event (pad, event);
  g_object_unref (pad);

  if (ret == FALSE) {
    GST_WARNING_OBJECT (self,
        "Keyframe request failed: Event not handled (must be requested from a subscriber element)");
  }

  return ret;
}

/* Connect input elements begin */
/* Payloading configuration begin */
static GstCaps *
kms_base_rtp_endpoint_get_caps_from_rtpmap (const gchar *media,
    const gchar *pt, const gchar *rtpmap)
{
  GstCaps *caps = NULL;
  gint clock_rate;
  gchar *codec_name = NULL;

  if (rtpmap == NULL) {
    GST_WARNING ("rtpmap is NULL for media '%s'", media);
    return NULL;
  }

  if (!sdp_utils_get_data_from_rtpmap (rtpmap, &codec_name, &clock_rate)) {
    return NULL;
  }

  caps = gst_caps_new_simple ("application/x-rtp",
      "media", G_TYPE_STRING, media,
      "payload", G_TYPE_INT, (gint)strtol(pt, NULL, 10),
      "clock-rate", G_TYPE_INT, clock_rate,
      "encoding-name", G_TYPE_STRING,
      kms_utils_get_caps_codec_name_from_sdp (codec_name), NULL);

  g_free (codec_name);

  return caps;
}

static GstElementFactory *
select_payloader (GList *filtered_list)
{
  GstElementFactory *payloader_factory = NULL;
  GList *l;

  for (l = filtered_list; l != NULL && payloader_factory == NULL; l = l->next) {
    gchar *factory_name;

    payloader_factory = GST_ELEMENT_FACTORY (l->data);
    if (gst_element_factory_get_num_pad_templates (payloader_factory) != 2) {
      payloader_factory = NULL;
    }
    // Avoid non payloader elements that cab be confused
    factory_name = gst_object_get_name (GST_OBJECT (payloader_factory));
    if (g_str_equal ("rtpredenc", factory_name)) {
      payloader_factory = NULL;
    }
    if (g_str_equal ("rtpulpfecenc", factory_name)) {
      payloader_factory = NULL;
    }
    if (g_str_equal ("rtppassthroughpay", factory_name)) {
      payloader_factory = NULL;
    }
    g_free (factory_name);
  }

  return payloader_factory;
}

static GstElementFactory *
search_payloader (const GstCaps *caps)
{
  GList *payloader_list, *filtered_list;
  GstElementFactory *payloader_factory = NULL;

  payloader_list =
      gst_element_factory_list_get_elements (GST_ELEMENT_FACTORY_TYPE_PAYLOADER,
      GST_RANK_NONE);

  filtered_list =
      gst_element_factory_list_filter (payloader_list, caps, GST_PAD_SRC, TRUE);

  payloader_factory = select_payloader (filtered_list);

  if (payloader_factory == NULL) {
    gst_plugin_feature_list_free (filtered_list);
    filtered_list = gst_element_factory_list_filter (payloader_list, caps,
        GST_PAD_SRC, FALSE);

    payloader_factory = select_payloader (filtered_list);
  }

  gst_plugin_feature_list_free (filtered_list);
  gst_plugin_feature_list_free (payloader_list);

  return payloader_factory;
}

static GstElement *
kms_base_rtp_endpoint_get_payloader_for_caps (KmsBaseRtpEndpoint *self,
    GstCaps *caps)
{
  GstElementFactory *factory;
  GstElement *payloader = NULL;
  GParamSpec *pspec;

  factory = search_payloader (caps);

  if (factory == NULL) {
    goto end;
  }

  payloader = gst_element_factory_create (factory, NULL);

  pspec = g_object_class_find_property (G_OBJECT_GET_CLASS (payloader), "pt");
  if (pspec != NULL && G_PARAM_SPEC_VALUE_TYPE (pspec) == G_TYPE_UINT) {
    GstStructure *st = gst_caps_get_structure (caps, 0);
    gint payload;

    if (gst_structure_get_int (st, "payload", &payload)) {
      g_object_set (payloader, "pt", payload, NULL);
    }
  }

  pspec = g_object_class_find_property (G_OBJECT_GET_CLASS (payloader),
      "config-interval");
  if (pspec != NULL && G_PARAM_SPEC_VALUE_TYPE (pspec) == G_TYPE_INT) {
    g_object_set (payloader, "config-interval", 1, NULL);
  }

  pspec = g_object_class_find_property (G_OBJECT_GET_CLASS (payloader),
      "picture-id-mode");
  if (pspec != NULL && G_TYPE_IS_ENUM (G_PARAM_SPEC_VALUE_TYPE (pspec))) {
    /* Set picture id so that remote peer can determine continuity if there */
    /* are lost FEC packets and if it has to NACK them */
    g_object_set (payloader, "picture-id-mode", PICTURE_ID_15_BIT, NULL);
  }

  pspec = g_object_class_find_property (G_OBJECT_GET_CLASS (payloader), "mtu");
  if (pspec != NULL && G_PARAM_SPEC_VALUE_TYPE (pspec) == G_TYPE_UINT) {
    g_object_set (payloader, "mtu", self->priv->mtu, NULL);
  }

end:

  return payloader;
}

static GstElement *
kms_base_rtp_endpoint_get_depayloader_for_caps (GstCaps *caps,
    KmsPtsTracker *pts)
{
  GstElementFactory *factory;
  GstElement *depayloader = NULL;
  GList *payloader_list, *filtered_list, *l;

  payloader_list =
      gst_element_factory_list_get_elements
      (GST_ELEMENT_FACTORY_TYPE_DEPAYLOADER, GST_RANK_NONE);
  filtered_list =
      gst_element_factory_list_filter (payloader_list, caps, GST_PAD_SINK,
      FALSE);

  if (filtered_list == NULL) {
    goto end;
  }

  for (l = filtered_list; l != NULL; l = l->next) {
    factory = GST_ELEMENT_FACTORY (l->data);

    if (factory == NULL) {
      continue;
    }

    if (g_strcmp0 (gst_plugin_feature_get_name (factory), "asteriskh263")
        == 0) {
      /* Do not use asteriskh263 for H263 */
      continue;
    }

    depayloader = gst_element_factory_create (factory, NULL);

    if (depayloader != NULL) {
      kms_utils_depayloader_monitor_pts_out_tracked (depayloader, pts);
      break;
    }
  }

end:
  gst_plugin_feature_list_free (filtered_list);
  gst_plugin_feature_list_free (payloader_list);

  return depayloader;
}

static void
add_mark_data_cb (GstPad *pad,
    KmsMediaType type,
    GstClockTimeDiff t, KmsList *meta_data, gpointer user_data)
{
  E2EProbeData *data = (E2EProbeData *) user_data;
  StreamE2EAvgStat *stat;

  stat = kms_list_lookup (meta_data, data->id);

  if (stat != NULL) {
    GST_WARNING_OBJECT (pad,
        "Can not mark buffer for e2e latency. "
        "Already used ID: %s", data->id);
  } else {
    /* add mark data to this meta */
    kms_list_prepend (meta_data, g_strdup (data->id),
        kms_stats_stream_e2e_avg_stat_ref (data->stat));
  }
}

static void
kms_base_rtp_endpoint_configure_2e2_latency (KmsBaseRtpEndpoint *self,
    GstPad *pad, KmsElementPadType padtype)
{
  StreamE2EAvgStat *stat;
  E2EProbeData *data;
  KmsMediaType type;
  gchar *id;

  switch (padtype) {
    case KMS_ELEMENT_PAD_TYPE_AUDIO:
      type = KMS_MEDIA_TYPE_AUDIO;
      break;
    case KMS_ELEMENT_PAD_TYPE_VIDEO:
      type = KMS_MEDIA_TYPE_VIDEO;
      break;
    default:
      GST_DEBUG_OBJECT (self, "No e2e stats will be collected for pad type %u",
          padtype);
      return;
  }

  id = kms_stats_create_id_for_pad (GST_ELEMENT (self), pad);

  KMS_ELEMENT_LOCK (self);

  stat = g_hash_table_lookup (self->priv->stats.avg_e2e, id);

  if (stat == NULL) {
    stat = kms_stats_stream_e2e_avg_stat_new (type);
    g_hash_table_insert (self->priv->stats.avg_e2e, g_strdup (id), stat);
  }

  data = e2e_probe_data_new ();
  data->id = id;
  data->stat = kms_stats_stream_e2e_avg_stat_ref (stat);

  KMS_ELEMENT_UNLOCK (self);

  kms_stats_add_buffer_latency_notification_probe (pad, add_mark_data_cb,
      TRUE /* lock the data */ , data, (GDestroyNotify) e2e_probe_data_destroy);
}

static void
kms_base_rtp_endpoint_do_connect_payloader (ConnectPayloaderData *data)
{
  GST_DEBUG_OBJECT (data->self, "Connecting payloader %" GST_PTR_FORMAT,
      data->payloader);

  if (g_atomic_int_compare_and_exchange (&data->connected_flag, FALSE, TRUE)) {
    GstPad *target = gst_element_get_static_pad (data->payloader, "sink");
    GstPad *sinkpad;

    sinkpad = kms_element_connect_sink_target (KMS_ELEMENT (data->self), target,
        data->type);
    kms_base_rtp_endpoint_configure_2e2_latency (data->self, sinkpad,
        data->type);
    g_object_unref (target);
  } else {
    GST_WARNING_OBJECT (data->self,
        "Connected flag already set for payloader %" GST_PTR_FORMAT,
        data->payloader);
  }
}

static void
kms_base_rtp_endpoint_connect_payloader_cb (KmsIRtpConnection *conn, gpointer d)
{
  ConnectPayloaderData *data = d;

  kms_base_rtp_endpoint_do_connect_payloader (data);

  /* DTLS is already connected, so we do not need to be attached to this */
  /* signal any more. We can free the tmp data without waiting for the   */
  /* object to be realeased.                                             */
  g_signal_handlers_disconnect_by_data (conn, data);
}

static void
kms_base_rtp_endpoint_connect_payloader_async (KmsBaseRtpEndpoint *self,
    KmsIRtpConnection *conn, GstElement *payloader, KmsElementPadType type)
{
  ConnectPayloaderData *data;
  gboolean connected = FALSE;
  gulong handler_id = 0;

  data = connect_payloader_data_new (self, payloader, type);

  handler_id = g_signal_connect_data (conn, "connected",
      G_CALLBACK (kms_base_rtp_endpoint_connect_payloader_cb),
      kms_ref_struct_ref (KMS_REF_STRUCT_CAST (data)),
      (GClosureNotify) kms_ref_struct_unref, 0);

  g_object_get (conn, "connected", &connected, NULL);

  if (connected) {
    if (handler_id) {
      g_signal_handler_disconnect (conn, handler_id);
    }

    kms_base_rtp_endpoint_do_connect_payloader (data);
  } else {
    GST_DEBUG_OBJECT (self, "Media not connected, waiting for signal");
  }

  kms_ref_struct_unref (KMS_REF_STRUCT_CAST (data));
}

static void
kms_base_rtp_endpoint_connect_payloader (KmsBaseRtpEndpoint *self,
    KmsIRtpConnection *conn,
    KmsElementPadType type, GstElement *payloader, const gchar *rtpbin_pad_name)
{
  GstElement *rtpbin = self->priv->rtpbin;
  GstElement *input_element;
  gchar *payloader_name;

  gst_bin_add (GST_BIN (self), payloader);
  gst_element_sync_state_with_parent (payloader);

  payloader_name = gst_object_get_name (GST_OBJECT (payloader));
  if (g_str_has_prefix (payloader_name, "rtpav1pay")) {
    GstElement *parser = gst_element_factory_make ("av1parse", NULL);

    // FIXME: we could set it automatically using the auto-header-extension
    // and not setting it on kms_base_rtp_endpoint_add_rtp_hdr_ext_probe on kmsbasertpendpoint.c
    g_object_set (payloader, "auto-header-extension", FALSE, NULL);
    gst_bin_add (GST_BIN (self), parser);
    gst_element_sync_state_with_parent (parser);
    gst_element_link (parser, payloader);
    input_element = parser;
  } else {
    input_element = payloader;
  }
  g_free (payloader_name);

  gst_element_link_pads (payloader, "src", rtpbin, rtpbin_pad_name);

  kms_base_rtp_endpoint_connect_payloader_async (self, conn, input_element,
      type);
}

static void
kms_base_rtp_endpoint_set_media_payloader (KmsBaseRtpEndpoint *self,
    KmsBaseRtpSession *sess,
    KmsSdpMediaHandler *handler, const GstSDPMedia *media)
{
  const gchar *media_str = gst_sdp_media_get_media (media);
  GstElement *payloader;
  GstCaps *caps = NULL;
  guint j, f_len;
  const gchar *rtpbin_pad_name;
  KmsElementPadType type;

  f_len = gst_sdp_media_formats_len (media);
  for (j = 0; j < f_len && caps == NULL; j++) {
    const gchar *pt = gst_sdp_media_get_format (media, j);
    const gchar *rtpmap = sdp_utils_sdp_media_get_rtpmap (media, pt);

    caps = kms_base_rtp_endpoint_get_caps_from_rtpmap (media_str, pt, rtpmap);
  }

  if (caps == NULL) {
    GST_WARNING_OBJECT (self, "Caps not found for media '%s'", media_str);
    return;
  }

  GST_DEBUG_OBJECT (self, "Found caps: %" GST_PTR_FORMAT, caps);

  payloader = kms_base_rtp_endpoint_get_payloader_for_caps (self, caps);
  gst_caps_unref (caps);

  if (payloader == NULL) {
    GST_WARNING_OBJECT (self, "Payloader not found for media '%s'", media_str);
    return;
  }

  GST_DEBUG_OBJECT (self, "Found payloader %" GST_PTR_FORMAT, payloader);

  if (g_strcmp0 (AUDIO_STREAM_NAME, media_str) == 0) {
    type = KMS_ELEMENT_PAD_TYPE_AUDIO;
    rtpbin_pad_name = AUDIO_RTPBIN_SEND_RTP_SINK;
  } else if (g_strcmp0 (VIDEO_STREAM_NAME, media_str) == 0) {
    /* TODO: check if is needed for audio  */
    kms_base_rtp_endpoint_config_rtp_hdr_ext (self, media, payloader);
    type = KMS_ELEMENT_PAD_TYPE_VIDEO;
    rtpbin_pad_name = VIDEO_RTPBIN_SEND_RTP_SINK;
  } else {
    rtpbin_pad_name = NULL;
    g_object_unref (payloader);
  }

  if (rtpbin_pad_name != NULL) {
    KmsIRtpConnection *conn;

    conn = kms_base_rtp_session_get_connection (sess, handler);
    if (conn == NULL) {
      return;
    }

    kms_base_rtp_endpoint_connect_payloader (self, conn, type, payloader,
        rtpbin_pad_name);
  }
}

/* Payloading configuration end */

static void
kms_base_rtp_endpoint_connect_input_elements (KmsBaseSdpEndpoint *base_endpoint,
    KmsSdpSession *sess)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (base_endpoint);
  KmsBaseRtpSession *base_rtp_sess = KMS_BASE_RTP_SESSION (sess);
  guint i, len;

  len = gst_sdp_message_medias_len (sess->neg_sdp);

  for (i = 0; i < len; i++) {
    const GstSDPMedia *neg_media = gst_sdp_message_get_media (sess->neg_sdp, i);
    KmsSdpMediaHandler *handler;
    const gchar *media;

    if (sdp_utils_media_is_inactive (neg_media)) {
      GST_DEBUG_OBJECT (self, "Media at possition %u is inactive", i);
      continue;
    }

    handler = kms_sdp_agent_get_handler_by_index (sess->agent, i);

    if (handler == NULL) {
      GST_ERROR_OBJECT (self, "No media handler got for media at %u", i);
      continue;
    }

    media = gst_sdp_media_get_media (neg_media);

    if (g_strcmp0 (media, AUDIO_STREAM_NAME) == 0
        || g_strcmp0 (media, VIDEO_STREAM_NAME) == 0) {
      kms_base_rtp_endpoint_set_media_payloader (self, base_rtp_sess, handler,
          neg_media);
    }

    g_object_unref (handler);
  }
}

/* Connect input elements end */

static void
connection_state_changed (KmsSdpSession *sess,
    guint new_state, KmsBaseRtpEndpoint *self)
{
  g_signal_emit (self, obj_signals[CONNECTION_STATE_CHANGED], 0, sess->id_str,
      new_state);
}

static void
dtmf_event_detected (KmsBaseRtpSession *session,
    gint number,
    gboolean end,
    gint volume,
    gint duration, const gchar *media_type, KmsBaseRtpEndpoint *self)
{
  // You can now react to the detected DTMF
  g_print ("[DTMF DETECTED] num=%d end=%d vol=%d dur=%d media=%s\n", number,
      end, volume, duration, media_type ? media_type : "unknown");

  // Optionally re-emit on endpoint (if needed elsewhere)
  g_signal_emit (self, obj_signals[DTMF_EVENT_DETECTED], 0, number, end, volume,
      duration, media_type);
}

static void
kms_base_rtp_endpoint_create_session_internal (KmsBaseSdpEndpoint *base_sdp,
    gint id, KmsSdpSession **sess)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (base_sdp);
  gboolean media_stats;

  if (*sess == NULL) {
    goto end;
  }

  if (self->priv->sess != NULL) {
    GST_ERROR_OBJECT (self, "Only one session allowed");
    goto end;
  }

  self->priv->sess = KMS_BASE_RTP_SESSION (*sess);

  g_object_get (base_sdp, "media-stats", &media_stats, NULL);

  if (media_stats) {
    kms_base_rtp_session_enable_connections_stats (KMS_BASE_RTP_SESSION
        (*sess));
  }

  g_signal_connect (*sess, "connection-state-changed",
      (GCallback) connection_state_changed, self);

  g_signal_connect (*sess, "dtmf-event-detected", G_CALLBACK (dtmf_event_detected), self        // user_data
      );
end:

  /* Chain up */
  KMS_BASE_SDP_ENDPOINT_CLASS (kms_base_rtp_endpoint_parent_class)
      ->create_session_internal (base_sdp, id, sess);
}

static void
complete_caps_with_fb (GstCaps *caps,
    const GstSDPMedia *media, const gchar *payload)
{
  gboolean fir, pli;
  guint a;

  fir = pli = FALSE;

  for (a = 0;; a++) {
    const gchar *attr;

    attr = gst_sdp_media_get_attribute_val_n (media, SDP_MEDIA_RTCP_FB, a);
    if (attr == NULL) {
      break;
    }

    if (sdp_utils_rtcp_fb_attr_check_type (attr, payload, RTCP_FB_CCM_FIR)) {
      fir = TRUE;
      continue;
    }

    if (sdp_utils_rtcp_fb_attr_check_type (attr, payload, RTCP_FB_NACK_PLI)) {
      pli = TRUE;
      continue;
    }
  }

  if (fir) {
    gst_caps_set_simple (caps, "rtcp-fb-ccm-fir", G_TYPE_BOOLEAN, fir, NULL);
  }
  if (pli) {
    gst_caps_set_simple (caps, "rtcp-fb-nack-pli", G_TYPE_BOOLEAN, pli, NULL);
  }
}

static void
str_remove_white_spaces (gchar *src)
{
  gchar *wr, *r;

  wr = r = src;

  do {
    if (*r != ' ')
      *wr++ = *r;
  } while (*r++);
}

static void
complement_caps_with_fmtp_attrs (GstCaps *caps, const gchar *fmtp_attr)
{
  gchar **attrs, **vars, *params;

  // Example:
  // SDP line  == "a=fmtp:102 level-asymmetry-allowed=1;packetization-mode=1; profile-level-id=42001f"
  // fmtp_attr == "102 level-asymmetry-allowed=1;packetization-mode=1; profile-level-id=42001f"

  attrs = g_strsplit (fmtp_attr, " ", 0);

  // attrs[0] == "102"
  // attrs[1] == "level-asymmetry-allowed=1;packetization-mode=1;"
  // attrs[2] == "profile-level-id=42001f"
  // attrs[3] == NULL

  if (attrs[0] == NULL || attrs[1] == NULL) {
    goto end;
  }

  const gchar *fmtp_attr_params = fmtp_attr + strlen (attrs[0]) + 1;

  params = g_strdup (fmtp_attr_params);
  str_remove_white_spaces (params);

  // params == "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42001f"

  vars = g_strsplit (params, ";", 0);

  // vars[0] == "level-asymmetry-allowed=1"
  // vars[1] == "packetization-mode=1"
  // vars[2] == "profile-level-id=42001f"
  // vars[3] == NULL

  for (int i = 0; vars[i] != NULL; ++i) {
    if (strlen (vars[i]) == 0) {
      // vars[i] == ""
      continue;
    }

    const gintptr index_ptr = index_of (vars[i], '=');

    if (index_ptr < 0) {
      // vars[i] == "onlykey"
      // Skip, not a "key=value" attribute
      continue;
    }

    const gsize index = (gsize) index_ptr;

    gchar *key = g_strndup (vars[i], index);
    gchar *value =
        g_strndup (vars[i] + index + 1, strlen (vars[i]) - index - 1);

    gst_caps_set_simple (caps, key, G_TYPE_STRING, value, NULL);

    g_free (key);
    g_free (value);
  }

  g_free (params);
  g_strfreev (vars);

end:
  g_strfreev (attrs);
}

static GstCaps *
kms_base_rtp_endpoint_get_caps_for_pt (KmsBaseRtpEndpoint *self, guint pt)
{
  KmsBaseSdpEndpoint *base_endpoint = KMS_BASE_SDP_ENDPOINT (self);
  const GstSDPMessage *sdp =
      kms_base_sdp_endpoint_get_first_negotiated_sdp (base_endpoint);
  guint i, len;

  if (sdp == NULL) {
    GST_WARNING_OBJECT (self, "Negotiated session not set");
    return FALSE;
  }

  len = gst_sdp_message_medias_len (sdp);

  for (i = 0; i < len; i++) {
    const GstSDPMedia *media = gst_sdp_message_get_media (sdp, i);
    const gchar *media_str = gst_sdp_media_get_media (media);
    const gchar *rtpmap, *fmtp;
    guint j, f_len;

    f_len = gst_sdp_media_formats_len (media);
    for (j = 0; j < f_len; j++) {
      GstCaps *caps;
      const gchar *payload = gst_sdp_media_get_format (media, j);

      if ((gint)strtol(payload, NULL, 10) != pt) {
        continue;
      }

      rtpmap = sdp_utils_sdp_media_get_rtpmap (media, payload);
      caps = kms_base_rtp_endpoint_get_caps_from_rtpmap (media_str, payload,
          rtpmap);

      if (caps == NULL) {
        continue;
      }

      /* Configure codec if it is possible */
      fmtp = sdp_utils_sdp_media_get_fmtp (media, payload);

      if (fmtp != NULL) {
        complement_caps_with_fmtp_attrs (caps, fmtp);
      }

      complete_caps_with_fb (caps, media, payload);

      return caps;
    }
  }

  return NULL;
}

static GstCaps *
kms_base_rtp_endpoint_rtpbin_request_pt_map (GstElement *rtpbin,
    guint session, guint pt, KmsBaseRtpEndpoint *self)
{
  GstCaps *caps;

  GST_DEBUG_OBJECT (self, "Caps request for pt: %d", pt);

  /* TODO: we will need to use the session if medias share payload numbers */
  caps = kms_base_rtp_endpoint_get_caps_for_pt (self, pt);

  if (caps != NULL) {
    return caps;
  }

  caps = gst_caps_new_simple ("application/x-rtp", "payload", G_TYPE_INT, pt,
      NULL);

  GST_WARNING_OBJECT (self, "Caps not found pt: %d. Setting: %" GST_PTR_FORMAT,
      pt, caps);

  return caps;
}

static void
kms_base_rtp_endpoint_update_stats (KmsBaseRtpEndpoint *self,
    GstElement *depayloader, KmsMediaType media)
{
  KmsStatsProbe *probe;
  GstPad *pad;

  pad = gst_element_get_static_pad (depayloader, "sink");
  probe = kms_stats_probe_new (pad, media);
  g_object_unref (pad);

  KMS_ELEMENT_LOCK (self);

  if (self->priv->stats.enabled) {
    kms_stats_probe_latency_meta_set_valid (probe, TRUE);
  }

  self->priv->stats.probes = g_slist_prepend (self->priv->stats.probes, probe);

  KMS_ELEMENT_UNLOCK (self);
}

// static void
// on_dtmf_event (GstElement *depayloader, GstStructure *event, gpointer user_data)
// {
//   KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (user_data);

//   if (event != NULL) {
//     gint type, number, volume, duration;
//     gboolean state;

//     /* Extract DTMF event information */
//     if (gst_structure_get_int (event, "type", &type)
//         && gst_structure_get_int (event, "number", &number)
//         && gst_structure_get_int (event, "volume", &volume)
//         && gst_structure_get_int (event, "duration", &duration)
//         && gst_structure_get_boolean (event, "state", &state)) {

//       GST_INFO_OBJECT (self,
//           "DTMF Event: type=%d, number=%d, volume=%d, duration=%d, state=%s",
//           type, number, volume, duration, state ? "start" : "end");

//       /* Here you can emit your own signal or call a callback to handle DTMF */
//       /* For example: */
//       /* g_signal_emit (self, dtmf_signals[DTMF_RECEIVED], 0, number, state); */
//     }
//   }
// }

static gboolean
is_dtmf_caps (GstCaps *caps)
{
  GstStructure *s;
  const gchar *encoding_name;

  if (caps == NULL || gst_caps_is_empty (caps)) {
    return FALSE;
  }

  s = gst_caps_get_structure (caps, 0);
  if (s == NULL) {
    return FALSE;
  }

  encoding_name = gst_structure_get_string (s, "encoding-name");
  if (encoding_name == NULL) {
    return FALSE;
  }

  return g_strcmp0 (encoding_name, "telephone-event") == 0;
}

// static GstBusSyncReply
// kms_base_rtp_session_dtmf_bus_handler (GstBus *bus,
//     GstMessage *msg,
//     KmsBaseRtpSession *self)
// {
//   switch (GST_MESSAGE_TYPE (msg)) {
//   case GST_MESSAGE_ELEMENT: {
//     const GstStructure *s = gst_message_get_structure (msg);
//     if (gst_structure_has_name (s, "dtmf-event")) {
//       gint number, volume, duration;
//       gboolean end;

//       gst_structure_get_int (s, "number", &number);
//       gst_structure_get_boolean (s, "end", &end);
//       gst_structure_get_int (s, "volume", &volume);
//       gst_structure_get_int (s, "duration", &duration);

//       g_print (
//           "[PANKAJ DTMF DETECTED] Number: %d, End: %s, Volume: %d, Duration: %d\n",
//           number, end ? "true" : "false", volume, duration);

//       // Emit the DTMF_EVENT_DETECTED signal
//       g_signal_emit (self, obj_signals[DTMF_EVENT_DETECTED], 0, number, end,
//           volume, duration, "audio");

//       GST_INFO_OBJECT (self,
//           "DTMF Event: number=%d, end=%s, volume=%d, duration=%d", number,
//           end ? "true" : "false", volume, duration);

//     } else {
//       // Let other element messages pass through
//       return GST_BUS_PASS;
//     }
//     break;
//   }
//   default:
//     return GST_BUS_PASS;
//   }

//   return GST_BUS_PASS;
// }

/* Combined function to setup DTMF message handling */
// static void
// setup_dtmf_message_handler (GstElement *self)
// {
//   GstBus *pipeline_bus = gst_element_get_bus (GST_ELEMENT (self));
//   if (!pipeline_bus) {
//     g_print ("Pankaj Failed to get pipeline bus for DTMF handler setup\n");
//     return;
//   }

//   /* Set the sync handler to process DTMF events */
//   gst_bus_set_sync_handler (pipeline_bus,
//       (GstBusSyncHandler)kms_base_rtp_session_dtmf_bus_handler, self, NULL);

//   gst_object_unref (pipeline_bus);
//   g_print ("Pankaj Set up DTMF message handler\n");
// }

/* Parses the SSRC out of an rtpbin "recv_rtp_src_<session>_<ssrc>_<pt>" pad
 * name. Returns 0 if the name does not have that shape. */
static guint
kms_base_rtp_endpoint_ssrc_from_pad_name (const gchar *pad_name)
{
  const gchar *p = pad_name;
  guint underscores = 0;
  guint64 ssrc;
  gchar *end = NULL;

  while (*p != '\0' && underscores < 4) {
    if (*p == '_') {
      underscores++;
    }
    p++;
  }

  if (underscores < 4) {
    GST_WARNING ("Cannot parse SSRC from pad name '%s'", pad_name);
    return 0;
  }

  ssrc = g_ascii_strtoull (p, &end, 10);

  if (end == p || *end != '_' || ssrc > G_MAXUINT32) {
    GST_WARNING ("Cannot parse SSRC from pad name '%s'", pad_name);
    return 0;
  }

  return (guint) ssrc;
}

static GstPadProbeReturn
kms_base_rtp_endpoint_drop_probe (GstPad *pad, GstPadProbeInfo *info,
    gpointer user_data)
{
  return GST_PAD_PROBE_DROP;
}

static gint
kms_base_rtp_endpoint_takeover_silence_ms (KmsMediaType media)
{
  return (media == KMS_MEDIA_TYPE_VIDEO)
      ? BRANCH_TAKEOVER_SILENCE_VIDEO_MS : BRANCH_TAKEOVER_SILENCE_AUDIO_MS;
}

/* Truncating the monotonic clock to 32 bits is fine here: every use is a
 * difference, and signed wrap-around arithmetic stays correct for any interval
 * shorter than about 24 days. */
static gint
kms_base_rtp_endpoint_now_ms (void)
{
  return (gint) (g_get_monotonic_time () / 1000);
}

static gint *
kms_base_rtp_endpoint_activity_slot (KmsBaseRtpEndpoint *self,
    KmsMediaType media)
{
  return (media == KMS_MEDIA_TYPE_AUDIO)
      ? &self->priv->audio_recv_last_ms : &self->priv->video_recv_last_ms;
}

/* Backdates a media's activity so that a parked branch may take it at once.
 * Used when a media loses its branch outright: there is nothing left to wait
 * for, and making a parked SSRC sit out the full silence window would only add
 * dead air. */
static void
kms_base_rtp_endpoint_expire_activity (KmsBaseRtpEndpoint *self,
    KmsMediaType media)
{
  g_atomic_int_set (kms_base_rtp_endpoint_activity_slot (self, media),
      kms_base_rtp_endpoint_now_ms () - 2 * BRANCH_TAKEOVER_SILENCE_VIDEO_MS);
}

static void kms_base_rtp_endpoint_queue_revive (KmsBaseRtpEndpoint *self,
    const gchar *pad_name);
/* The probe every branch carries for its whole life, on its rtpbin pad.
 *
 * While the branch is attached it only records that data is arriving. That
 * record is what makes a takeover decision possible at all: it is how a parked
 * branch can tell whether the SSRC that replaced it is still sending.
 *
 * While the branch is parked it swallows data, and watches for its own SSRC to
 * resume. Dropping rather than leaving the pad unlinked is deliberate: a DROP
 * makes gst_pad_push() report GST_FLOW_OK upstream, whereas an unlinked pad
 * reports GST_FLOW_NOT_LINKED and takes the whole pipeline down with an
 * "Internal data stream error".
 *
 * Runs on a streaming thread and takes NO locks. It must not: a thread holding
 * KMS_ELEMENT_LOCK may be inside gst_pad_remove_probe(), which waits for a
 * running probe callback to return, and waiting for that lock here would
 * deadlock the two. Everything it reads is therefore atomic.
 *
 * user_data is the branch. That is safe because the branch's last unref removes
 * this probe before freeing anything.
 */
static GstPadProbeReturn
kms_base_rtp_endpoint_branch_probe (GstPad *pad, GstPadProbeInfo *info,
    gpointer user_data)
{
  KmsRecvBranch *branch = user_data;
  KmsBaseRtpEndpoint *self = branch->endpoint;
  gboolean is_data;
  gint now, silent_for;

  is_data = (GST_PAD_PROBE_INFO_TYPE (info) & (GST_PAD_PROBE_TYPE_BUFFER
          | GST_PAD_PROBE_TYPE_BUFFER_LIST)) != 0;

  if (!g_atomic_int_get (&branch->drop)) {
    /* Attached. Only a depayloader branch speaks for the media: a
     * telephone-event sibling shares the session but must not make the media
     * look alive on its own. */
    if (is_data && branch->type == KMS_RECV_BRANCH_DEPAYLOADER) {
      g_atomic_int_set (kms_base_rtp_endpoint_activity_slot (self,
              branch->media), kms_base_rtp_endpoint_now_ms ());
    }

    return GST_PAD_PROBE_OK;
  }

  /* Parked. */
  if (!is_data) {
    GstEvent *event = gst_pad_probe_info_get_event (info);

    /* The pad has no peer, so passing an event pushes it nowhere -- but it is
     * still recorded in the pad's sticky store, and that is what keeps
     * gst_pad_get_current_caps() truthful for a later revival. EOS is the
     * exception: replaying it would end the revived stream before it began. */
    return (event != NULL && GST_EVENT_TYPE (event) == GST_EVENT_EOS)
        ? GST_PAD_PROBE_DROP : GST_PAD_PROBE_OK;
  }

  if (branch->type != KMS_RECV_BRANCH_DEPAYLOADER) {
    return GST_PAD_PROBE_DROP;  /* DTMF and fake branches never claim a media */
  }

  /* This SSRC is sending again. Wait for the one that replaced it to fall
   * silent first: right after a switchover it is still draining packets that
   * were already in flight, and reclaiming the branch from under those would
   * rebuild the depayloader on every switchover rather than only on a genuine
   * resume. */
  now = kms_base_rtp_endpoint_now_ms ();
  silent_for = now - g_atomic_int_get (
      kms_base_rtp_endpoint_activity_slot (self, branch->media));

  if (silent_for <= kms_base_rtp_endpoint_takeover_silence_ms (branch->media)) {
    return GST_PAD_PROBE_DROP;
  }

  /* Compare-and-swap, not a plain flag: several buffers can be in this probe at
   * once, and only the first of them may queue the revival. */
  if (!g_atomic_int_compare_and_exchange (&branch->revive_pending, 0, 1)) {
    return GST_PAD_PROBE_DROP;
  }

  GST_INFO_OBJECT (self, "Remote %s SSRC %u resumed; reviving its branch",
      kms_utils_media_type_to_str (branch->media), branch->ssrc);

  kms_base_rtp_endpoint_queue_revive (self, branch->pad_name);

  /* Still parked: data only flows once the worker has linked the branch. */
  return GST_PAD_PROBE_DROP;
}

/* Disposes of an element away from any streaming thread. Ordering follows
 * remove_on_unlinked_async() in kmsagnosticbin.c: remove from the bin while
 * still PAUSED, then go to NULL. Consumes the reference it is given. */
static void
kms_base_rtp_endpoint_remove_element_async (gpointer data, gpointer user_data)
{
  GstElement *element = GST_ELEMENT_CAST (data);
  GstObject *parent;

  gst_element_set_locked_state (element, TRUE);

  parent = gst_object_get_parent (GST_OBJECT (element));
  if (parent != NULL) {
    gst_bin_remove (GST_BIN (parent), element);
    gst_object_unref (parent);
  }

  gst_element_set_state (element, GST_STATE_NULL);
  gst_object_unref (element);
}

/* Drops the stats probe that kms_base_rtp_endpoint_update_stats() installed on
 * this element's sink pad. Without this, every retired depayloader stays
 * pinned -- with a live buffer probe -- until the endpoint is destroyed. */
static void
kms_base_rtp_endpoint_remove_stats_probe (KmsBaseRtpEndpoint *self,
    GstElement *element)
{
  GstPad *pad;
  GSList *l;

  pad = gst_element_get_static_pad (element, "sink");
  if (pad == NULL) {
    return;
  }

  KMS_ELEMENT_LOCK (self);

  for (l = self->priv->stats.probes; l != NULL; l = l->next) {
    if (kms_stats_probe_watches (l->data, pad)) {
      kms_stats_probe_destroy (l->data);
      self->priv->stats.probes =
          g_slist_delete_link (self->priv->stats.probes, l);
      break;
    }
  }

  KMS_ELEMENT_UNLOCK (self);

  gst_object_unref (pad);
}

/* Unlinks a branch's element on both sides and queues it for disposal. Does
 * not consume the reference it is given.
 *
 * Both unlinks have to happen here and now. Leaving the downstream one to the
 * worker thread's gst_bin_remove() would race the caller, which is about to
 * link a replacement into the agnosticbin's single always-sink pad. */
static void
kms_base_rtp_endpoint_dispose_branch_element (KmsBaseRtpEndpoint *self,
    GstElement *element)
{
  GstPad *src_pad, *sink_pad, *peer;

  /* Whatever is still in flight inside the element must not reach a pad that
   * is about to be unlinked: that would report GST_FLOW_NOT_LINKED back
   * upstream and error out the pipeline. Returning DROP makes gst_pad_push()
   * report GST_FLOW_OK instead. The probe needs no bookkeeping, as it goes
   * away with the element. */
  src_pad = gst_element_get_static_pad (element, "src");
  if (src_pad != NULL) {
    gst_pad_add_probe (src_pad,
        GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST
        | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
        kms_base_rtp_endpoint_drop_probe, NULL, NULL);
  }

  /* Upstream first, so no new data enters the element. The peer here is the
   * rtpbin pad, which stays alive: the branch holds a reference to it. */
  sink_pad = gst_element_get_static_pad (element, "sink");
  if (sink_pad != NULL) {
    peer = gst_pad_get_peer (sink_pad);
    if (peer != NULL) {
      gst_pad_unlink (peer, sink_pad);
      gst_object_unref (peer);
    }
    gst_object_unref (sink_pad);
  }

  /* Then downstream. This one cannot be left to the worker thread's
   * gst_bin_remove(): the caller is about to link a replacement into the
   * agnosticbin's single always-sink pad, and would race it. */
  if (src_pad != NULL) {
    peer = gst_pad_get_peer (src_pad);
    if (peer != NULL) {
      gst_pad_unlink (src_pad, peer);
      gst_object_unref (peer);
    }
    gst_object_unref (src_pad);
  }

  /* During dispose the pool is already gone; GstBin then disposes of the
   * element itself when it tears down its children. */
  if (self->priv->remove_pool != NULL) {
    g_thread_pool_push (self->priv->remove_pool, gst_object_ref (element),
        NULL);
  }
}

/* Parks a receive branch: takes it out of the pipeline but leaves it registered,
 * so that it can be attached again if its SSRC starts sending. Idempotent, and
 * safe to call from a streaming thread.
 *
 * Tearing the branch down synchronously is not an option here. Setting an
 * element to GST_STATE_NULL deactivates its sink pad, which takes that pad's
 * stream lock -- but the caller is rtpbin's session thread, which serves every
 * SSRC of the session and may itself be blocked inside the agnosticbin. So:
 * stop data reaching the branch, unlink it, and let a worker thread dispose of
 * the element.
 *
 * The pad keeps its branch probe, which from here on swallows whatever arrives
 * and watches for the SSRC to resume.
 */
static void
kms_base_rtp_endpoint_detach_branch (KmsBaseRtpEndpoint *self,
    KmsRecvBranch *branch)
{
  GstElement *element;

  /* pad-removed and a switchover can both reach this for the same branch */
  KMS_ELEMENT_LOCK (self);

  if (branch->detached) {
    KMS_ELEMENT_UNLOCK (self);
    return;
  }
  branch->detached = TRUE;

  /* A media left with no branch at all has nothing to wait for, so let a parked
   * SSRC take it immediately rather than sitting out the silence window. */
  if (self->priv->audio_recv == branch) {
    self->priv->audio_recv = NULL;
    kms_base_rtp_endpoint_expire_activity (self, KMS_MEDIA_TYPE_AUDIO);
  }
  if (self->priv->video_recv == branch) {
    self->priv->video_recv = NULL;
    kms_base_rtp_endpoint_expire_activity (self, KMS_MEDIA_TYPE_VIDEO);
  }

  /* Hand the element over to this call. Leaving it on the branch would let a
   * revival overwrite a pointer to an element already queued for disposal. */
  element = branch->element;
  branch->element = NULL;

  KMS_ELEMENT_UNLOCK (self);

  /* Park the pad. A mode change, not a probe installation: the probe has been
   * there since the branch was created and stays there, so that this SSRC can
   * be attached anew if it resumes. Must happen before the unlink below. */
  g_atomic_int_set (&branch->drop, 1);

  GST_INFO_OBJECT (self, "Detach %s branch, SSRC: %u, pad: %s",
      kms_utils_media_type_to_str (branch->media), branch->ssrc,
      branch->pad_name);

  if (element == NULL) {
    return;
  }

  if (branch->type == KMS_RECV_BRANCH_DEPAYLOADER) {
    kms_base_rtp_endpoint_remove_stats_probe (self, element);
  }

  kms_base_rtp_endpoint_dispose_branch_element (self, element);
  gst_object_unref (element);
}

/* Last resort when a depayloader cannot be linked: the rtpbin pad must never
 * be left unlinked, so feed it to a fakesink. This media is lost, but the
 * endpoint survives and the next SSRC gets a clean attempt. */
static void
kms_base_rtp_endpoint_branch_fallback_to_fakesink (KmsBaseRtpEndpoint *self,
    KmsRecvBranch *branch)
{
  GstElement *fakesink, *element;
  GstPad *sink_pad;

  GST_WARNING_OBJECT (self, "Discarding %s SSRC %u: its depayloader could not"
      " be linked", kms_utils_media_type_to_str (branch->media), branch->ssrc);

  KMS_ELEMENT_LOCK (self);

  if (self->priv->audio_recv == branch) {
    self->priv->audio_recv = NULL;
    kms_base_rtp_endpoint_expire_activity (self, KMS_MEDIA_TYPE_AUDIO);
  }
  if (self->priv->video_recv == branch) {
    self->priv->video_recv = NULL;
    kms_base_rtp_endpoint_expire_activity (self, KMS_MEDIA_TYPE_VIDEO);
  }

  element = branch->element;
  branch->element = NULL;

  KMS_ELEMENT_UNLOCK (self);

  /* Get rid of the depayloader that could not be linked. It may already be
   * linked to the agnosticbin, if only the upstream link failed. */
  if (element != NULL) {
    kms_base_rtp_endpoint_remove_stats_probe (self, element);
    kms_base_rtp_endpoint_dispose_branch_element (self, element);
    gst_object_unref (element);
  }

  fakesink = kms_utils_element_factory_make ("fakesink", PLUGIN_NAME);
  g_object_set (fakesink, "async", FALSE, "sync", FALSE, NULL);
  gst_bin_add (GST_BIN (self), fakesink);
  gst_element_sync_state_with_parent (fakesink);

  KMS_ELEMENT_LOCK (self);
  branch->type = KMS_RECV_BRANCH_FAKE;
  branch->element = gst_object_ref (fakesink);
  branch->detached = FALSE;
  KMS_ELEMENT_UNLOCK (self);

  /* Linked, even if only to a fakesink, so the probe must stop dropping. */
  g_atomic_int_set (&branch->drop, 0);
  g_atomic_int_set (&branch->revive_pending, 0);

  sink_pad = gst_element_get_static_pad (fakesink, "sink");
  if (sink_pad != NULL) {
    if (gst_pad_link (branch->rtpbin_pad, sink_pad) != GST_PAD_LINK_OK) {
      GST_ERROR_OBJECT (self, "Cannot link pad %s to a fakesink either",
          branch->pad_name);
    }
    gst_object_unref (sink_pad);
  }
}

/* Keyframe monitor begin */

/* Per attached video depayloader; see the comment on KmsKeyframeMode. A new
 * one is built on every attach, so an SSRC change or revival starts afresh and
 * an RTCP-unresponsive verdict never carries over to a different sender.
 *
 * Refcounted: each probe holds a reference and drops it from its destroy
 * notify, which runs when the probe is removed or the depayloader's pads go
 * away. Nothing here points at the KmsRecvBranch, which pad-removed may free
 * while a probe is still around. */
typedef struct _KmsKeyframeMonitor
{
  /* Not reffed, as for KmsRecvBranch::endpoint: the depayloader carrying the
   * probes is a child of the endpoint and cannot outlive it. */
  KmsBaseRtpEndpoint *endpoint;
  guint ssrc;
  KmsKeyframeMode mode;
  gboolean rtcp_fb;             /* PLI or FIR negotiated for this payload */

  /* SMART + rtcp_fb only; guarded by mutex */
  GMutex mutex;
  gint64 pending_since_us;      /* RTCP request outstanding since; 0 if none */
  guint misses;                 /* consecutive requests left unanswered */
  gboolean unresponsive;        /* latched: RTCP no longer used for this SSRC */
} KmsKeyframeMonitor;

static void
kms_keyframe_monitor_clear (KmsKeyframeMonitor *monitor)
{
  g_mutex_clear (&monitor->mutex);
}

static KmsKeyframeMonitor *
kms_keyframe_monitor_new (KmsBaseRtpEndpoint *endpoint, guint ssrc,
    KmsKeyframeMode mode, gboolean rtcp_fb)
{
  KmsKeyframeMonitor *monitor = g_atomic_rc_box_new0 (KmsKeyframeMonitor);

  monitor->endpoint = endpoint;
  monitor->ssrc = ssrc;
  monitor->mode = mode;
  monitor->rtcp_fb = rtcp_fb;
  g_mutex_init (&monitor->mutex);

  return monitor;
}

static KmsKeyframeMonitor *
kms_keyframe_monitor_ref (KmsKeyframeMonitor *monitor)
{
  return g_atomic_rc_box_acquire (monitor);
}

static void
kms_keyframe_monitor_unref (gpointer monitor)
{
  g_atomic_rc_box_release_full (monitor,
      (GDestroyNotify) kms_keyframe_monitor_clear);
}

/* Called on streaming threads: takes no lock but its own. */
static void
kms_base_rtp_endpoint_emit_keyframe_needed (KmsBaseRtpEndpoint *self,
    guint ssrc, const gchar *reason)
{
  gint64 now = g_get_monotonic_time ();
  gboolean emit = FALSE;

  g_mutex_lock (&self->priv->keyframe_mutex);
  if (self->priv->last_keyframe_needed_us == 0
      || now - self->priv->last_keyframe_needed_us >=
      KEYFRAME_NEEDED_MIN_INTERVAL_US) {
    self->priv->last_keyframe_needed_us = now;
    emit = TRUE;
  }
  g_mutex_unlock (&self->priv->keyframe_mutex);

  if (!emit) {
    GST_TRACE_OBJECT (self, "Keyframe needed (SSRC %u, %s): throttled", ssrc,
        reason);
    return;
  }

  GST_DEBUG_OBJECT (self, "Keyframe needed from SSRC %u: %s", ssrc, reason);
  g_signal_emit (G_OBJECT (self), obj_signals[KEYFRAME_NEEDED], 0, ssrc,
      reason);
}

/* Upstream events leaving the depayloader towards rtpbin. Decides, for every
 * keyframe request, whether the application is told and whether RTCP still
 * gets to carry it. */
static GstPadProbeReturn
kms_keyframe_monitor_request_probe (GstPad *pad, GstPadProbeInfo *info,
    gpointer user_data)
{
  KmsKeyframeMonitor *monitor = user_data;
  GstEvent *event = gst_pad_probe_info_get_event (info);
  const gchar *reason = NULL;
  gboolean drop = FALSE;

  if (event == NULL || !gst_video_event_is_force_key_unit (event)) {
    return GST_PAD_PROBE_OK;
  }

  if (monitor->mode == KMS_KEYFRAME_MODE_BOTH) {
    reason = KEYFRAME_REASON_BOTH;
  } else if (!monitor->rtcp_fb) {
    /* rtpbin would discard it anyway; nothing to drop */
    reason = KEYFRAME_REASON_NO_RTCP_FB;
  } else {
    g_mutex_lock (&monitor->mutex);
    if (monitor->unresponsive) {
      reason = KEYFRAME_REASON_RTCP_UNRESPONSIVE;
      drop = TRUE;
    } else if (monitor->pending_since_us == 0) {
      monitor->pending_since_us = g_get_monotonic_time ();
    }
    g_mutex_unlock (&monitor->mutex);
  }

  if (reason != NULL) {
    kms_base_rtp_endpoint_emit_keyframe_needed (monitor->endpoint,
        monitor->ssrc, reason);
  }

  /* A dropped upstream event reports success to whoever sent it */
  return drop ? GST_PAD_PROBE_DROP : GST_PAD_PROBE_OK;
}

static gboolean
kms_keyframe_monitor_find_keyframe (GstBuffer **buffer, guint idx,
    gpointer user_data)
{
  if (!GST_BUFFER_FLAG_IS_SET (*buffer, GST_BUFFER_FLAG_DELTA_UNIT)) {
    *(gboolean *) user_data = TRUE;
    return FALSE;
  }

  return TRUE;
}

/* Depayloader output, SMART with rtcp-fb only: judges whether the RTCP
 * requests are being answered. No timer is needed, because a stream that lost
 * packets keeps delivering delta frames while it waits for its keyframe. */
static GstPadProbeReturn
kms_keyframe_monitor_buffer_probe (GstPad *pad, GstPadProbeInfo *info,
    gpointer user_data)
{
  KmsKeyframeMonitor *monitor = user_data;
  gboolean keyframe = FALSE;
  gboolean latched = FALSE;
  guint misses;

  if (GST_PAD_PROBE_INFO_TYPE (info) & GST_PAD_PROBE_TYPE_BUFFER) {
    GstBuffer *buffer = gst_pad_probe_info_get_buffer (info);

    keyframe = !GST_BUFFER_FLAG_IS_SET (buffer, GST_BUFFER_FLAG_DELTA_UNIT);
  } else if (GST_PAD_PROBE_INFO_TYPE (info) & GST_PAD_PROBE_TYPE_BUFFER_LIST) {
    gst_buffer_list_foreach (gst_pad_probe_info_get_buffer_list (info),
        kms_keyframe_monitor_find_keyframe, &keyframe);
  } else {
    return GST_PAD_PROBE_OK;
  }

  g_mutex_lock (&monitor->mutex);
  if (monitor->unresponsive || monitor->pending_since_us == 0) {
    /* Nothing outstanding: a keyframe now is the sender's own doing */
  } else if (keyframe) {
    monitor->pending_since_us = 0;
    monitor->misses = 0;
  } else if (g_get_monotonic_time () - monitor->pending_since_us >=
      KEYFRAME_RTCP_TIMEOUT_US) {
    monitor->pending_since_us = 0;
    monitor->misses++;
    if (monitor->misses >= KEYFRAME_RTCP_MAX_MISSES) {
      monitor->unresponsive = TRUE;
      latched = TRUE;
    }
  }
  misses = monitor->misses;
  g_mutex_unlock (&monitor->mutex);

  if (latched) {
    GST_WARNING_OBJECT (monitor->endpoint, "Video SSRC %u ignored %u RTCP"
        " keyframe requests in a row; no more RTCP requests to it, emitting"
        " keyframe-needed instead", monitor->ssrc, misses);
    kms_base_rtp_endpoint_emit_keyframe_needed (monitor->endpoint,
        monitor->ssrc, KEYFRAME_REASON_RTCP_UNRESPONSIVE);
  }

  return GST_PAD_PROBE_OK;
}

static gboolean
kms_base_rtp_endpoint_caps_have_rtcp_fb (const GstCaps *caps)
{
  const GstStructure *st;
  gboolean pli = FALSE, fir = FALSE;

  if (caps == NULL || gst_caps_get_size (caps) == 0) {
    return FALSE;
  }

  st = gst_caps_get_structure (caps, 0);
  gst_structure_get_boolean (st, "rtcp-fb-nack-pli", &pli);
  gst_structure_get_boolean (st, "rtcp-fb-ccm-fir", &fir);

  return pli || fir;
}

/* Installs the keyframe monitor on a video depayloader that is about to be
 * linked. A no-op in RTCP mode, which leaves today's path untouched. */
static void
kms_base_rtp_endpoint_monitor_keyframes (KmsBaseRtpEndpoint *self,
    KmsRecvBranch *branch, GstElement *depayloader)
{
  KmsKeyframeMode mode = g_atomic_int_get (&self->priv->keyframe_mode);
  KmsKeyframeMonitor *monitor;
  gboolean rtcp_fb;
  GstPad *pad;

  if (mode == KMS_KEYFRAME_MODE_RTCP) {
    return;
  }

  rtcp_fb = kms_base_rtp_endpoint_caps_have_rtcp_fb (branch->caps);
  monitor = kms_keyframe_monitor_new (self, branch->ssrc, mode, rtcp_fb);

  GST_INFO_OBJECT (self, "Keyframe mode %s for video SSRC %u (rtcp-fb: %s)",
      mode == KMS_KEYFRAME_MODE_BOTH ? "BOTH" : "SMART", branch->ssrc,
      rtcp_fb ? "yes" : "no");

  pad = gst_element_get_static_pad (depayloader, "sink");
  if (pad != NULL) {
    gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_EVENT_UPSTREAM,
        kms_keyframe_monitor_request_probe, kms_keyframe_monitor_ref (monitor),
        kms_keyframe_monitor_unref);
    gst_object_unref (pad);
  }

  /* Only SMART with rtcp-fb has RTCP answers to judge */
  if (mode == KMS_KEYFRAME_MODE_SMART && rtcp_fb) {
    pad = gst_element_get_static_pad (depayloader, "src");
    if (pad != NULL) {
      gst_pad_add_probe (pad,
          GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST,
          kms_keyframe_monitor_buffer_probe, kms_keyframe_monitor_ref (monitor),
          kms_keyframe_monitor_unref);
      gst_object_unref (pad);
    }
  }

  kms_keyframe_monitor_unref (monitor);
}

/* Keyframe monitor end */

/* Builds a branch's element from `caps` and puts it into the pipeline, making it
 * the branch that feeds its media's agnosticbin.
 *
 * Used both for a brand new pad and to revive a parked branch whose SSRC has
 * started sending again; in the latter case the element was disposed of when the
 * branch was parked, so it is built afresh here.
 *
 * The caller must hold the stream lock of branch->rtpbin_pad. Without it the
 * jitterbuffer task could start pushing on a pad that has no peer yet, and
 * report NOT_LINKED.
 *
 * Returns TRUE if the branch ended up carrying media.
 */
static gboolean
kms_base_rtp_endpoint_attach_branch (KmsBaseRtpEndpoint *self,
    KmsRecvBranch *branch)
{
  KmsRecvBranch *old = NULL;
  KmsRecvBranchType type;
  GstElement *agnostic, *element;
  KmsPtsTracker *pts;
  GstCaps *caps;
  gboolean linked = TRUE;

  /* Current caps first: if the remote resumed this SSRC with a renegotiated
   * payload type, a remembered copy would build the wrong depayloader and emit
   * silent rubbish -- a worse failure than the one being fixed. But a parked
   * pad may have none, and gst_pad_query_caps() on one answers with the
   * template, i.e. ANY, which would match some arbitrary depayloader. So fall
   * back to what this branch last saw. */
  caps = gst_pad_get_current_caps (branch->rtpbin_pad);
  if (caps == NULL) {
    caps = gst_pad_query_caps (branch->rtpbin_pad, NULL);
  }
  if (caps != NULL && (gst_caps_is_any (caps) || gst_caps_is_empty (caps))) {
    gst_caps_unref (caps);
    caps = NULL;
  }
  if (caps == NULL && branch->caps != NULL) {
    caps = gst_caps_ref (branch->caps);
  }

  if (caps == NULL) {
    GST_WARNING_OBJECT (self, "No caps on %s; leaving SSRC %u parked",
        branch->pad_name, branch->ssrc);
    g_atomic_int_set (&branch->revive_pending, 0);
    return FALSE;
  }

  gst_caps_replace (&branch->caps, caps);

  if (branch->media == KMS_MEDIA_TYPE_AUDIO) {
    agnostic = kms_element_get_audio_agnosticbin (KMS_ELEMENT (self));
    pts = self->priv->audio_pts;
  } else {
    agnostic = kms_element_get_video_agnosticbin (KMS_ELEMENT (self));
    pts = self->priv->video_pts;
  }

  /* Build the element this pad will feed */
  if (is_dtmf_caps (caps)) {
    /* A telephone-event stream is a sibling of the audio stream, not a
     * replacement for it, so it never becomes the current branch. */
    element = kms_utils_element_factory_make ("fakesink", PLUGIN_NAME);
    g_object_set (element, "async", FALSE, "sync", FALSE, NULL);
    type = KMS_RECV_BRANCH_DTMF;
  } else if ((element =
          kms_base_rtp_endpoint_get_depayloader_for_caps (caps, pts)) != NULL) {
    type = KMS_RECV_BRANCH_DEPAYLOADER;
  } else {
    GST_WARNING_OBJECT (self, "Depayloader not found for caps %" GST_PTR_FORMAT,
        caps);
    element = kms_utils_element_factory_make ("fakesink", PLUGIN_NAME);
    g_object_set (element, "async", FALSE, "sync", FALSE, NULL);
    type = KMS_RECV_BRANCH_FAKE;
  }

  /* A revival gets a new element, so it needs a new stats probe too: the old
   * one was destroyed along with the element this branch used to have. */
  if (type == KMS_RECV_BRANCH_DEPAYLOADER) {
    kms_base_rtp_endpoint_update_stats (self, element, branch->media);
  }

  gst_bin_add (GST_BIN (self), element);
  gst_element_sync_state_with_parent (element);

  gst_caps_unref (caps);

  /* Register, and claim the media if this is a real depayloader */
  KMS_ELEMENT_LOCK (self);

  /* The branch may have been retired while the element was being built, by
   * pad-removed or by its pad name being re-added. Attaching it then would link
   * a pad nobody owns any more. */
  if (branch->removed || self->priv->recv_branches == NULL
      || g_hash_table_lookup (self->priv->recv_branches,
          branch->pad_name) != branch) {
    KMS_ELEMENT_UNLOCK (self);
    GST_DEBUG_OBJECT (self, "Branch %s retired while attaching; discarding",
        branch->pad_name);
    /* gst_bin_add() took the element's floating reference, so there is nothing
     * to unref here: the disposal worker drops the bin's own one. */
    kms_base_rtp_endpoint_dispose_branch_element (self, element);
    g_atomic_int_set (&branch->revive_pending, 0);
    return FALSE;
  }

  branch->type = type;
  branch->element = gst_object_ref (element);
  branch->detached = FALSE;

  if (type == KMS_RECV_BRANCH_DEPAYLOADER) {
    if (branch->session == AUDIO_RTP_SESSION) {
      old = self->priv->audio_recv;
      self->priv->audio_recv = branch;
      /* Also tells kms_base_rtp_endpoint_stop_signal() which SSRC is live, so
       * that a BYE for this one is not mistaken for a stale one. */
      self->priv->audio_config->ssrc = branch->ssrc;
    } else {
      old = self->priv->video_recv;
      self->priv->video_recv = branch;
      self->priv->video_config->ssrc = branch->ssrc;
    }

    if (old == branch) {
      old = NULL;
    }

    /* Start this branch's silence clock now, on its behalf. Without it the
     * first straggler from the branch being superseded would read a stale
     * timestamp, conclude the media had gone quiet, and bounce it straight
     * back. */
    g_atomic_int_set (kms_base_rtp_endpoint_activity_slot (self, branch->media),
        kms_base_rtp_endpoint_now_ms ());
  }

  KMS_ELEMENT_UNLOCK (self);

  /* Detach the previous branch BEFORE linking: the agnosticbin has a single
   * always-sink pad, so it has to be free for the new link to succeed. */
  if (old != NULL) {
    /* Anchor the switch to wall-clock and to the PTS the outgoing branch
     * leaves behind: the incoming depayloader inherits exactly that value, and
     * its own "First buffer out" line reports what it starts from. */
    GstClockTime running_time = GST_CLOCK_TIME_NONE;
    GstClock *clock = gst_element_get_clock (GST_ELEMENT (self));

    if (clock != NULL) {
      running_time = gst_clock_get_time (clock)
          - gst_element_get_base_time (GST_ELEMENT (self));
      gst_object_unref (clock);
    }

    GST_INFO_OBJECT (self, "Remote %s SSRC changed: %u -> %u"
        ", running time: %" GST_TIME_FORMAT
        ", outgoing last PTS: %" GST_TIME_FORMAT,
        kms_utils_media_type_to_str (branch->media), old->ssrc, branch->ssrc,
        GST_TIME_ARGS (running_time),
        GST_TIME_ARGS (kms_pts_tracker_peek_last (pts)));
    kms_base_rtp_endpoint_detach_branch (self, old);
  }

  if (type == KMS_RECV_BRANCH_DEPAYLOADER) {
    linked = gst_element_link_pads (element, "src", agnostic, "sink");
    if (!linked) {
      GST_ERROR_OBJECT (self, "Failed to link depayloader to agnostic");
    }
  }

  if (linked) {
    GstPad *sink_pad = gst_element_get_static_pad (element, "sink");

    if (sink_pad == NULL) {
      GST_ERROR_OBJECT (self, "Element has no sink pad: %" GST_PTR_FORMAT,
          element);
      linked = FALSE;
    } else {
      if (gst_pad_link (branch->rtpbin_pad, sink_pad) != GST_PAD_LINK_OK) {
        GST_ERROR_OBJECT (self, "Failed to link rtpbin pad to %" GST_PTR_FORMAT,
            element);
        linked = FALSE;
      }
      gst_object_unref (sink_pad);
    }
  }

  /* Before data flows, so that the very first request is seen */
  if (linked && type == KMS_RECV_BRANCH_DEPAYLOADER
      && branch->session == VIDEO_RTP_SESSION) {
    kms_base_rtp_endpoint_monitor_keyframes (self, branch, element);
  }

  if (linked) {
    /* Only now may data flow. Until this point the probe has been dropping, so
     * no buffer can have reached a pad that was unlinked or half-linked. */
    g_atomic_int_set (&branch->drop, 0);
  }

  /* Cleared last and on every path, so that a revival which failed can be
   * retried by a later buffer instead of latching the branch off for good. */
  g_atomic_int_set (&branch->revive_pending, 0);

  /* The rtpbin pad must never be left unlinked; see the fallback's comment */
  if (!linked && type == KMS_RECV_BRANCH_DEPAYLOADER) {
    kms_base_rtp_endpoint_branch_fallback_to_fakesink (self, branch);
  }

  if (linked && type == KMS_RECV_BRANCH_DEPAYLOADER) {
    g_signal_emit (G_OBJECT (self), obj_signals[MEDIA_START], 0, branch->media,
        TRUE);
  }

  return linked && type == KMS_RECV_BRANCH_DEPAYLOADER;
}

/* Brings a parked branch back into the pipeline, after its branch probe saw the
 * SSRC start sending again.
 *
 * Runs on the revive pool rather than on the streaming thread that noticed,
 * because attaching builds an element and links it, and the noticing thread is
 * one of rtpbin's -- which serves every SSRC of the session and may itself be
 * blocked inside the agnosticbin.
 *
 * `data` is an owned KmsReviveJob (weak endpoint ref + pad name), not a
 * branch: by the time this runs, pad-removed or a same-name re-add may have
 * freed the branch it was queued for, and dispose may have freed the endpoint.
 */
/* Called from the branch probe, on a streaming thread. Hands the worker an
 * owned pad name and never a KmsRecvBranch pointer: by the time the task runs,
 * pad-removed may have retired that branch.
 *
 * This is the one place the probe path touches KMS_ELEMENT_LOCK, and only to
 * close the race against dispose() freeing the pool. It is safe because nothing
 * that holds the lock ever waits on this streaming thread. */
/* A queued revival. Holds the endpoint only weakly: dispose() lets queued
 * revivals run after it returns (it cannot wait for them), and the endpoint may
 * be finalized by then. A plain pointer here was a use-after-free -- the worker
 * took KMS_ELEMENT_LOCK on freed memory. */
typedef struct _KmsReviveJob
{
  GWeakRef self;
  gchar *pad_name;
} KmsReviveJob;

static void
kms_revive_job_free (KmsReviveJob *job)
{
  g_weak_ref_clear (&job->self);
  g_free (job->pad_name);
  g_free (job);
}

static void
kms_base_rtp_endpoint_queue_revive (KmsBaseRtpEndpoint *self,
    const gchar *pad_name)
{
  KmsReviveJob *job = g_new0 (KmsReviveJob, 1);

  g_weak_ref_init (&job->self, self);
  job->pad_name = g_strdup (pad_name);

  KMS_ELEMENT_LOCK (self);

  if (self->priv->revive_pool != NULL) {
    g_thread_pool_push (self->priv->revive_pool, job, NULL);
    job = NULL;
  }

  KMS_ELEMENT_UNLOCK (self);

  if (job != NULL) {
    kms_revive_job_free (job);
  }
}

static void
kms_base_rtp_endpoint_revive_branch_async (gpointer data, gpointer user_data)
{
  KmsReviveJob *job = data;
  KmsBaseRtpEndpoint *self;
  gchar *pad_name;
  KmsRecvBranch *branch = NULL, *current;
  GstPad *pad = NULL;
  gboolean revive = FALSE;
  gint silent_for;

  /* Strong reference for the whole task, or nothing if the endpoint is
   * already being disposed/finalized. */
  self = g_weak_ref_get (&job->self);
  pad_name = g_steal_pointer (&job->pad_name);
  kms_revive_job_free (job);

  if (self == NULL) {
    g_free (pad_name);
    return;
  }

  KMS_ELEMENT_LOCK (self);

  if (self->priv->recv_branches != NULL) {
    branch = g_hash_table_lookup (self->priv->recv_branches, pad_name);
  }

  if (branch != NULL && g_atomic_int_get (&branch->revive_pending)
      && !branch->removed) {
    /* Hold both across the work below. The branch reference is what lets
     * pad-removed run concurrently without freeing it underneath us, and the
     * pad reference keeps the pad alive while waiting for its stream lock --
     * which cannot be taken while holding KMS_ELEMENT_LOCK, because the branch
     * probe takes the two the other way round and that would deadlock. */
    kms_recv_branch_ref (branch);
    pad = gst_object_ref (branch->rtpbin_pad);
  } else {
    branch = NULL;
  }

  KMS_ELEMENT_UNLOCK (self);

  if (branch == NULL) {
    g_free (pad_name);
    gst_object_unref (self);
    return;
  }

  GST_PAD_STREAM_LOCK (pad);
  KMS_ELEMENT_LOCK (self);

  /* Everything decided before these locks were taken has to be checked again */
  if (branch->removed || !branch->detached) {
    goto done;
  }

  /* The SSRC that replaced this one may have resumed while this task sat in the
   * queue, in which case it keeps the branch and this one stays parked. Same
   * test the probe made, repeated here because it was made without a lock and
   * has had time to go stale. */
  current = (branch->session == AUDIO_RTP_SESSION)
      ? self->priv->audio_recv : self->priv->video_recv;

  silent_for = kms_base_rtp_endpoint_now_ms () - g_atomic_int_get (
      kms_base_rtp_endpoint_activity_slot (self, branch->media));

  if (current != NULL && current != branch
      && silent_for <= kms_base_rtp_endpoint_takeover_silence_ms (
          branch->media)) {
    GST_DEBUG_OBJECT (self, "SSRC %u is sending again, %u stays parked",
        current->ssrc, branch->ssrc);
    goto done;
  }

  revive = TRUE;

done:
  KMS_ELEMENT_UNLOCK (self);

  if (revive) {
    GST_INFO_OBJECT (self, "Revive %s branch, SSRC: %u, pad: %s",
        kms_utils_media_type_to_str (branch->media), branch->ssrc, pad_name);

    /* Deliberately not under KMS_ELEMENT_LOCK: this links into the agnosticbin,
     * and it re-checks under the lock itself whatever it needs to. */
    kms_base_rtp_endpoint_attach_branch (self, branch);
  } else {
    g_atomic_int_set (&branch->revive_pending, 0);
  }

  GST_PAD_STREAM_UNLOCK (pad);
  gst_object_unref (pad);
  kms_recv_branch_unref (branch);
  g_free (pad_name);
  /* May be the last reference: dispose() then runs on this pool thread, which
   * is fine -- it frees this pool with wait=FALSE, never waiting on itself. */
  gst_object_unref (self);
}

static void
kms_base_rtp_endpoint_rtpbin_pad_added (GstElement *rtpbin,
    GstPad *pad, KmsBaseRtpEndpoint *self)
{
  KmsRecvBranch *branch, *stale;
  KmsMediaType media;
  guint session, ssrc;
  GstCaps *caps;

  /* Classify the pad. rtpbin names it "recv_rtp_src_<session>_<ssrc>_<pt>",
   * so the prefix gives the media and the rest gives the SSRC. */
  if (g_str_has_prefix (GST_OBJECT_NAME (pad), AUDIO_RTPBIN_RECV_RTP_SRC)) {
    media = KMS_MEDIA_TYPE_AUDIO;
    session = AUDIO_RTP_SESSION;
  } else if (g_str_has_prefix (GST_OBJECT_NAME (pad),
          VIDEO_RTPBIN_RECV_RTP_SRC)) {
    media = KMS_MEDIA_TYPE_VIDEO;
    session = VIDEO_RTP_SESSION;

    if (self->priv->rl != NULL) {
      /* Replacing this without destroying the old one leaks a manager, and
       * a probe on a pad that is on its way out, for every new video SSRC. */
      g_clear_pointer (&self->priv->rl->event_manager,
          kms_utils_remb_event_manager_destroy);
      self->priv->rl->event_manager = kms_utils_remb_event_manager_create (pad);
    }
  } else {
    return;
  }

  /* Held until the pad is linked. Without it the jitterbuffer task could
   * start pushing on a pad that has no peer yet, and report NOT_LINKED. */
  GST_PAD_STREAM_LOCK (pad);

  ssrc = kms_base_rtp_endpoint_ssrc_from_pad_name (GST_OBJECT_NAME (pad));
  caps = gst_pad_query_caps (pad, NULL);

  GST_DEBUG_OBJECT (self, "New pad: %" GST_PTR_FORMAT ", SSRC: %u"
      ", caps: %" GST_PTR_FORMAT, pad, ssrc, caps);

  branch = kms_recv_branch_new (self, media, session, ssrc, pad);

  if (caps != NULL) {
    /* Seeds the fallback attach_branch() uses if the pad ever stops reporting
     * caps of its own. */
    gst_caps_replace (&branch->caps, caps);
    gst_caps_unref (caps);
  }

  KMS_ELEMENT_LOCK (self);

  if (self->priv->recv_branches == NULL) {
    /* dispose() has already run; there is nothing left to attach to */
    KMS_ELEMENT_UNLOCK (self);
    kms_recv_branch_unref (branch);
    GST_PAD_STREAM_UNLOCK (pad);
    return;
  }

  /* An SSRC that returns after rtpbin retired it produces a pad with the same
   * name. Take the stale branch out by hand rather than letting
   * g_hash_table_insert() run the destroy notify on it: the branch currently
   * feeding this media may BE that stale branch, and attach_branch would then
   * be left holding a pointer to freed memory. */
  stale = g_hash_table_lookup (self->priv->recv_branches, branch->pad_name);
  if (stale != NULL) {
    if (self->priv->audio_recv == stale) {
      self->priv->audio_recv = NULL;
    }
    if (self->priv->video_recv == stale) {
      self->priv->video_recv = NULL;
    }
    stale->removed = TRUE;
    g_atomic_int_set (&stale->revive_pending, 0);
    g_hash_table_steal (self->priv->recv_branches, stale->pad_name);
  }

  g_hash_table_insert (self->priv->recv_branches, branch->pad_name, branch);

  KMS_ELEMENT_UNLOCK (self);

  /* Outside the lock: detaching takes it, and removing the stale branch's
   * probe takes that pad's object lock. */
  if (stale != NULL) {
    kms_base_rtp_endpoint_detach_branch (self, stale);
    kms_recv_branch_retire (stale);
  }

  /* Watches this pad for as long as the branch exists: notes that data is
   * arriving while attached, and swallows it while parked. Armed only once the
   * branch is in the table, so that a revival it triggers can always find it --
   * one that could not would leave revive_pending latched for good. Nothing can
   * have been pushed meanwhile: this thread holds the pad's stream lock. */
  branch->probe_id = gst_pad_add_probe (pad,
      GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST
      | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
      kms_base_rtp_endpoint_branch_probe, kms_recv_branch_ref (branch),
      kms_recv_branch_probe_destroy);

  kms_base_rtp_endpoint_attach_branch (self, branch);

  GST_PAD_STREAM_UNLOCK (pad);
}

/* rtpbin releases a recv_rtp_src pad when its source goes away (RTCP timeout
 * or session teardown). Without this, recv_branches would grow for the life of
 * the endpoint, holding references to dead pads. */
static void
kms_base_rtp_endpoint_rtpbin_pad_removed (GstElement *rtpbin,
    GstPad *pad, KmsBaseRtpEndpoint *self)
{
  KmsRecvBranch *branch;

  KMS_ELEMENT_LOCK (self);

  /* dispose() disconnects this handler; this covers a call already running */
  if (self->priv->recv_branches == NULL) {
    KMS_ELEMENT_UNLOCK (self);
    return;
  }

  branch = g_hash_table_lookup (self->priv->recv_branches,
      GST_OBJECT_NAME (pad));

  if (branch == NULL) {
    KMS_ELEMENT_UNLOCK (self);
    return;
  }

  /* Nothing is carrying this media any more, so let a parked SSRC take it at
   * once rather than sitting out the full silence window. */
  if (self->priv->audio_recv == branch) {
    self->priv->audio_recv = NULL;
    kms_base_rtp_endpoint_expire_activity (self, KMS_MEDIA_TYPE_AUDIO);
  }
  if (self->priv->video_recv == branch) {
    self->priv->video_recv = NULL;
    kms_base_rtp_endpoint_expire_activity (self, KMS_MEDIA_TYPE_VIDEO);
  }

  /* The pad is gone for good, so this branch can never be revived. Says so
   * before releasing the lock, so that a revival already in flight gives up
   * instead of attaching a branch whose pad no longer exists. */
  branch->removed = TRUE;
  g_atomic_int_set (&branch->revive_pending, 0);

  /* Steal, so the hash table's destroy notify does not run while the branch is
   * still needed below. Detaching is idempotent, so it does not matter whether
   * a switchover already detached this one. */
  g_hash_table_steal (self->priv->recv_branches, branch->pad_name);

  KMS_ELEMENT_UNLOCK (self);

  kms_base_rtp_endpoint_detach_branch (self, branch);

  /* Removes the probe and drops the hash table's reference. A probe callback or
   * a revival still running holds its own, so the branch outlives this call if
   * it has to. */
  kms_recv_branch_retire (branch);
}

static GstPadProbeReturn
kms_base_rtp_endpoint_jitterbuffer_set_latency_probe (GstPad *pad,
    GstPadProbeInfo *info, gpointer user_data)
{
  GstElement *jitterbuffer = GST_PAD_PARENT (pad);
  gint latency = GPOINTER_TO_INT (user_data);

  GST_INFO_OBJECT (jitterbuffer, "Setting latency to %d ms", latency);
  g_object_set (jitterbuffer, "latency", latency, NULL);

  GST_INFO_OBJECT (jitterbuffer, "Jitterbuffer latency set; remove probe");

  return GST_PAD_PROBE_REMOVE;
}

// Latency is set only when there are actual buffers flowing out
static void
kms_base_rtp_endpoint_jitterbuffer_set_latency (GstElement *jitterbuffer,
    gint latency)
{
  GstPad *src_pad;

  GST_INFO_OBJECT (jitterbuffer, "Add probe: Set jitterbuffer latency");

  src_pad = gst_element_get_static_pad (jitterbuffer, "src");
  gst_pad_add_probe (src_pad,
      GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST,
      kms_base_rtp_endpoint_jitterbuffer_set_latency_probe,
      GINT_TO_POINTER (latency), NULL);
  g_object_unref (src_pad);
}

/* Diagnostic only. Reports the timeline a new SSRC's jitterbuffer starts on, so
 * that the gap a depayloader reports in "First buffer out" can be attributed:
 * either this jitterbuffer's segment is wrong, or the PTS inherited from the
 * previous SSRC is. Stays installed until it has seen a buffer, then leaves. */
typedef struct _JbTimelineProbe
{
  GstElement *endpoint;         /* owned */
  guint session;
  guint ssrc;
} JbTimelineProbe;

static void
kms_base_rtp_endpoint_jb_timeline_probe_free (JbTimelineProbe *probe)
{
  gst_object_unref (probe->endpoint);
  g_slice_free (JbTimelineProbe, probe);
}

static GstPadProbeReturn
kms_base_rtp_endpoint_jitterbuffer_timeline_probe (GstPad *pad,
    GstPadProbeInfo *info, gpointer user_data)
{
  JbTimelineProbe *probe = user_data;
  GstElement *jitterbuffer = GST_PAD_PARENT (pad);
  GstBuffer *buffer = NULL;
  GstClockTime running_time = GST_CLOCK_TIME_NONE;
  GstClock *clock;
  gint latency = -1;

  if (GST_PAD_PROBE_INFO_TYPE (info) & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) {
    GstEvent *event = gst_pad_probe_info_get_event (info);
    const GstSegment *segment = NULL;

    if (event == NULL || GST_EVENT_TYPE (event) != GST_EVENT_SEGMENT) {
      return GST_PAD_PROBE_OK;
    }

    gst_event_parse_segment (event, &segment);

    GST_INFO_OBJECT (jitterbuffer, "Timeline: session %u, SSRC %u, segment"
        ", base: %" GST_TIME_FORMAT
        ", start: %" GST_TIME_FORMAT
        ", time: %" GST_TIME_FORMAT
        ", rate: %f",
        probe->session, probe->ssrc,
        GST_TIME_ARGS (segment->base),
        GST_TIME_ARGS (segment->start),
        GST_TIME_ARGS (segment->time),
        segment->rate);

    return GST_PAD_PROBE_OK;
  }

  if (GST_PAD_PROBE_INFO_TYPE (info) & GST_PAD_PROBE_TYPE_BUFFER) {
    buffer = gst_pad_probe_info_get_buffer (info);
  }
  else if (GST_PAD_PROBE_INFO_TYPE (info) & GST_PAD_PROBE_TYPE_BUFFER_LIST) {
    GstBufferList *list = gst_pad_probe_info_get_buffer_list (info);

    if (list != NULL && gst_buffer_list_length (list) > 0) {
      buffer = gst_buffer_list_get (list, 0);
    }
  }

  if (buffer == NULL) {
    return GST_PAD_PROBE_OK;
  }

  clock = gst_element_get_clock (probe->endpoint);
  if (clock != NULL) {
    running_time = gst_clock_get_time (clock)
        - gst_element_get_base_time (probe->endpoint);
    gst_object_unref (clock);
  }

  g_object_get (jitterbuffer, "latency", &latency, NULL);

  /* This is the comparison that decides it: a PTS trailing the running time by
   * roughly the latency means the jitterbuffer is healthy, and any gap the
   * depayloader reports was inherited rather than produced here. */
  GST_INFO_OBJECT (jitterbuffer, "Timeline: session %u, SSRC %u, first buffer"
      ", PTS: %" GST_TIME_FORMAT
      ", DTS: %" GST_TIME_FORMAT
      ", running time: %" GST_TIME_FORMAT
      ", latency: %d ms; remove probe",
      probe->session, probe->ssrc,
      GST_TIME_ARGS (GST_BUFFER_PTS (buffer)),
      GST_TIME_ARGS (GST_BUFFER_DTS (buffer)),
      GST_TIME_ARGS (running_time), latency);

  return GST_PAD_PROBE_REMOVE;
}

static void
kms_base_rtp_endpoint_jitterbuffer_report_timeline (GstElement *jitterbuffer,
    guint session, guint ssrc, KmsBaseRtpEndpoint *self)
{
  JbTimelineProbe *probe = g_slice_new0 (JbTimelineProbe);
  GstPad *src_pad = gst_element_get_static_pad (jitterbuffer, "src");

  probe->endpoint = gst_object_ref (GST_ELEMENT (self));
  probe->session = session;
  probe->ssrc = ssrc;

  GST_INFO_OBJECT (jitterbuffer, "Add probe: Report SSRC %u timeline", ssrc);

  gst_pad_add_probe (src_pad,
      GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST
      | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
      kms_base_rtp_endpoint_jitterbuffer_timeline_probe, probe,
      (GDestroyNotify) kms_base_rtp_endpoint_jb_timeline_probe_free);
  g_object_unref (src_pad);
}

static void
kms_base_rtp_endpoint_rtpbin_new_jitterbuffer (GstElement *rtpbin,
    GstElement *jitterbuffer,
    guint session, guint ssrc, KmsBaseRtpEndpoint *self)
{
  KmsRTPSessionStats *rtp_stats;
  KmsSSRCStats *ssrc_stats;

  g_object_set (jitterbuffer, "mode", 4 /* synced */ , "do-lost", TRUE,
      "latency", JB_INITIAL_LATENCY, NULL);

  kms_base_rtp_endpoint_jitterbuffer_report_timeline (jitterbuffer, session,
      ssrc, self);

  switch (session) {
    case AUDIO_RTP_SESSION:{
      kms_base_rtp_endpoint_jitterbuffer_set_latency (jitterbuffer,
          JB_READY_AUDIO_LATENCY);

      break;
    }
    case VIDEO_RTP_SESSION:{
      kms_base_rtp_endpoint_jitterbuffer_set_latency (jitterbuffer,
          JB_READY_VIDEO_LATENCY);

      break;
    }
    default:
      break;
  }

  KMS_ELEMENT_LOCK (self);

  rtp_stats = g_hash_table_lookup (self->priv->stats.rtp_stats,
      GUINT_TO_POINTER (session));

  if (rtp_stats != NULL) {
    ssrc_stats = ssrc_stats_new (ssrc, jitterbuffer);
    rtp_stats->ssrcs = g_slist_prepend (rtp_stats->ssrcs, ssrc_stats);
  } else {
    GST_ERROR_OBJECT (self, "Session %u exists for SSRC %u", session, ssrc);
  }

  KMS_ELEMENT_UNLOCK (self);

  if (session == VIDEO_RTP_SESSION) {
    gboolean rtcp_nack = kms_base_rtp_endpoint_is_video_rtcp_nack (self);

    g_object_set (jitterbuffer, "do-retransmission", rtcp_nack,
        "rtx-next-seqnum", FALSE, NULL);
  }
}

static void
kms_base_rtp_endpoint_stop_signal (KmsBaseRtpEndpoint *self,
    guint session, guint ssrc)
{
  gboolean local = TRUE;
  KmsMediaType media;

  KMS_ELEMENT_LOCK (self);

  if (ssrc == self->priv->audio_config->ssrc) {
    local = FALSE;
    self->priv->audio_config->ssrc = 0;
  } else if (ssrc == self->priv->video_config->ssrc) {
    local = FALSE;
    self->priv->video_config->ssrc = 0;
  } else {
    /* A BYE or timeout for an SSRC already superseded by a newer one. Falling
     * through here would emit MEDIA_STOP with local=TRUE, wrongly reporting
     * that our own side stopped. */
    KMS_ELEMENT_UNLOCK (self);
    GST_DEBUG_OBJECT (self, "BYE/timeout for stale SSRC %u, ignoring", ssrc);
    return;
  }

  KMS_ELEMENT_UNLOCK (self);

  switch (session) {
    case AUDIO_RTP_SESSION:
      media = KMS_MEDIA_TYPE_AUDIO;
      break;
    case VIDEO_RTP_SESSION:
      media = KMS_MEDIA_TYPE_VIDEO;
      break;
    default:
      GST_WARNING_OBJECT (self, "No media supported for session %u", session);
      return;
  }

  g_signal_emit (G_OBJECT (self), obj_signals[MEDIA_STOP], 0, media, local);
}

static void
ssrc_stats_add_jitter_stats (GstStructure *ssrc_stats,
    GstElement *jitter_buffer)
{
  GstStructure *jitter_stats;
  guint percent, latency;

  g_object_get (jitter_buffer, "percent", &percent, "latency", &latency,
      "stats", &jitter_stats, NULL);

  if (jitter_stats == NULL)
    return;

  /* Append adition fields to the stats */
  gst_structure_set (jitter_stats, "latency", G_TYPE_UINT, latency, "percent",
      G_TYPE_UINT, percent, NULL);

  /* Append jitter buffer stats to the ssrc stats */
  gst_structure_set (ssrc_stats, "jitter-buffer", GST_TYPE_STRUCTURE,
      jitter_stats, NULL);

  gst_structure_free (jitter_stats);
}

static GstElement *
rtp_session_stats_get_jitter_buffer (KmsRTPSessionStats *rtp_stats, guint ssrc)
{
  GSList *e;

  for (e = rtp_stats->ssrcs; e != NULL; e = e->next) {
    KmsSSRCStats *ssrc_stats = e->data;

    if (ssrc_stats->ssrc == ssrc)
      return ssrc_stats->jitter_buffer;
  }

  return NULL;
}

static const GstStructure *
get_structure_from_id (const GstStructure *structure, const gchar *fieldname)
{
  const GValue *value;

  if (!gst_structure_has_field (structure, fieldname)) {
    GST_DEBUG ("No structure '%s' found", fieldname);
    return NULL;
  }

  value = gst_structure_get_value (structure, fieldname);

  if (!GST_VALUE_HOLDS_STRUCTURE (value)) {
    gchar *str_val;

    str_val = g_strdup_value_contents (value);
    GST_WARNING ("Unexpected field type (%s) = %s", fieldname, str_val);
    g_free (str_val);

    return NULL;
  }

  return gst_value_get_structure (value);
}

static void
set_outbound_additional_params (const GstStructure *session_stats,
    const gchar *ssrc_id, guint rtt, guint fraction_lost, gint packet_lost)
{
  const GstStructure *ssrc_stats;

  ssrc_stats = get_structure_from_id (session_stats, ssrc_id);

  if (ssrc_stats == NULL) {
    return;
  }

  gst_structure_set ((GstStructure *) ssrc_stats, "round-trip-time",
      G_TYPE_UINT, rtt, "outbound-fraction-lost", G_TYPE_UINT, fraction_lost,
      "outbound-packet-lost", G_TYPE_INT, packet_lost, NULL);
}

static gboolean
filter_rtp_source (GstSDPDirection direction, gboolean internal)
{
  switch (direction) {
    case GST_SDP_DIRECTION_SENDONLY:
      /* filter non internal sources */
      return !internal;
    case GST_SDP_DIRECTION_RECVONLY:
      /* filter internal sources */
      return internal;
    case GST_SDP_DIRECTION_SENDRECV:
      return FALSE;
    default:
      return TRUE;
  }
}

static void
append_rtp_session_stats (gpointer *session,
    KmsRTPSessionStats *rtp_stats, GstStructure *stats)
{
  GstStructure *session_stats;
  gchar *str_session;
  GValueArray *arr;
  gchar *ssrc_id = NULL;
  guint i, f_lost, rtt;
  gint p_lost;

  p_lost = f_lost = rtt = 0;

  g_object_get (rtp_stats->rtp_session, "stats", &session_stats, NULL);

  if (session_stats == NULL)
    return;

  /* Get stats for each source */
  g_object_get (rtp_stats->rtp_session, "sources", &arr, NULL);

  for (i = 0; i < arr->n_values; i++) {
    GstElement *jitter_buffer;
    GstStructure *source_stats;
    gboolean internal;
    GObject *source;
    GValue *val;
    gchar *name;
    guint source_ssrc;
    const gchar *id;

// FIXME 'g_value_array_get_nth' is deprecated: Use 'GArray' instead
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    val = g_value_array_get_nth (arr, i);
#pragma GCC diagnostic pop

    source = g_value_get_object (val);

    // GStreamer RTPSource stats: https://gstreamer.freedesktop.org/documentation/rtpmanager/RTPSource.html#RTPSource:stats
    // WebRTC Stats: https://www.w3.org/TR/webrtc-stats/
    //
    // The combination of "internal" and "is-sender" tells the equivalence with RTCStatsType:
    // * internal && is-sender: "outbound-rtp".
    // * internal && !is-sender: "inbound-rtp".
    // * !internal && is-sender: "remote-outbound-rtp".
    // * !internal && !is-sender: "remote-inbound-rtp".

    g_object_get (source, "stats", &source_stats, "ssrc", &source_ssrc, NULL);
    gst_structure_get (source_stats, "internal", G_TYPE_BOOLEAN, &internal,
        NULL);

    name = g_strdup_printf ("ssrc-%u", source_ssrc);

    if (internal) {
      if (ssrc_id == NULL) {
        ssrc_id = g_strdup (name);
      } else {
        GST_WARNING ("Session %d has more than 1 internal source",
            GPOINTER_TO_UINT (session));
      }
    } else {
      gst_structure_get (source_stats, "rb-round-trip", G_TYPE_UINT, &rtt,
          "rb-fractionlost", G_TYPE_UINT, &f_lost, "rb-packetslost", G_TYPE_INT,
          &p_lost, NULL);
    }

    if (filter_rtp_source (rtp_stats->direction, internal)) {
      gst_structure_free (source_stats);
      g_free (name);
      continue;
    }

    id = kms_utils_get_uuid (source);

    if (id == NULL) {
      /* Assign a unique ID to each SSRC which will */
      /* be provided in statistics */
      kms_utils_set_uuid (source);

      id = kms_utils_get_uuid (source);
    }

    gst_structure_set (source_stats, "id", G_TYPE_STRING, id, NULL);

    jitter_buffer =
        rtp_session_stats_get_jitter_buffer (rtp_stats, source_ssrc);

    if (jitter_buffer != NULL) {
      ssrc_stats_add_jitter_stats (source_stats, jitter_buffer);
    }

    gst_structure_set (session_stats, name, GST_TYPE_STRUCTURE, source_stats,
        NULL);

    gst_structure_free (source_stats);
    g_free (name);
  }

  if (ssrc_id != NULL) {
    set_outbound_additional_params (session_stats, ssrc_id, rtt, f_lost,
        p_lost);
    g_free (ssrc_id);
  }

  // FIXME 'g_value_array_free' is deprecated: Use 'GArray' instead
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
  g_value_array_free (arr);
#pragma GCC diagnostic pop

  str_session = g_strdup_printf ("session-%u", GPOINTER_TO_UINT (session));
  gst_structure_set (stats, str_session, GST_TYPE_STRUCTURE, session_stats,
      NULL);

  gst_structure_free (session_stats);
  g_free (str_session);
}

static GstStructure *
kms_base_rtp_endpoint_add_rtp_stats (KmsBaseRtpEndpoint *self,
    GstStructure *stats, const gchar *selector)
{
  KmsRTPSessionStats *rtp_stats;
  guint session_id;

  if (selector == NULL) {
    /* No selector provided. All stats will be generated */
    g_hash_table_foreach (self->priv->stats.rtp_stats,
        (GHFunc) append_rtp_session_stats, stats);
    return stats;
  }

  if (g_strcmp0 (selector, AUDIO_STREAM_NAME) == 0) {
    session_id = AUDIO_RTP_SESSION;
  } else if (g_strcmp0 (selector, VIDEO_STREAM_NAME) == 0) {
    session_id = VIDEO_RTP_SESSION;
  } else {
    GST_WARNING_OBJECT (self, "Invalid selector provided: %s", selector);
    return stats;
  }

  rtp_stats = g_hash_table_lookup (self->priv->stats.rtp_stats,
      GUINT_TO_POINTER (session_id));

  if (rtp_stats == NULL) {
    GST_DEBUG_OBJECT (self, "No available stats for '%s'", selector);
    return stats;
  }

  append_rtp_session_stats (GUINT_TO_POINTER (session_id), rtp_stats, stats);

  return stats;
}

static void
kms_base_rtp_endpoint_set_property (GObject *object,
    guint property_id, const GValue *value, GParamSpec *pspec)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (object);

  KMS_ELEMENT_LOCK (self);

  switch (property_id) {
    case PROP_RTCP_MUX:
      self->priv->rtcp_mux = g_value_get_boolean (value);
      break;
    case PROP_RTCP_NACK:
      self->priv->rtcp_nack = g_value_get_boolean (value);
      break;
    case PROP_RTCP_REMB:
      self->priv->rtcp_remb = g_value_get_boolean (value);
      break;
    case PROP_MIN_VIDEO_RECV_BW:{
      guint v = g_value_get_uint (value);

      guint max_recv_bw;

      g_object_get (self, "max-video-recv-bandwidth", &max_recv_bw, NULL);

      if (max_recv_bw != 0 && v > max_recv_bw) {
        v = max_recv_bw;
        GST_WARNING_OBJECT (object,
            "Trying to set min > max. Setting %" G_GUINT32_FORMAT, v);
      }

      self->priv->min_video_recv_bw = v;
      break;
    }
    case PROP_MIN_VIDEO_SEND_BW:{
      guint v = g_value_get_uint (value);

      if ((v != 0) && (v > self->priv->max_video_send_bw)) {
        v = self->priv->max_video_send_bw;
        GST_WARNING_OBJECT (object,
            "Trying to set min > max. Setting %" G_GUINT32_FORMAT, v);
      }

      self->priv->min_video_send_bw = v;
      break;
    }
    case PROP_MAX_VIDEO_SEND_BW:{
      guint v = g_value_get_uint (value);

      if ((v != 0) && (v < self->priv->min_video_send_bw)) {
        v = self->priv->min_video_send_bw;
        GST_WARNING_OBJECT (object,
            "Trying to set max < min. Setting %" G_GUINT32_FORMAT, v);
      }

      self->priv->max_video_send_bw = v;
      break;
    }
    case PROP_REMB_PARAMS:
      if (self->priv->rl != NULL) {
        GstStructure *params = g_value_get_boxed (value);

        GST_DEBUG_OBJECT (self,
            "Set to already created RembLocal and RembRemote");
        kms_remb_local_set_params (self->priv->rl, params);
        kms_remb_remote_set_params (self->priv->rm, params);
      } else {
        GST_DEBUG_OBJECT (self, "Set to aux structure");
        if (self->priv->remb_params != NULL) {
          gst_structure_free (self->priv->remb_params);
        }
        self->priv->remb_params = g_value_dup_boxed (value);
      }
      break;
    case PROP_MIN_PORT:{
      guint v = g_value_get_uint (value);

      if (v >= self->priv->max_port) {
        v = self->priv->max_port - 1;
        GST_WARNING_OBJECT (object,
            "Trying to set min-port >= max-port. Setting %" G_GUINT32_FORMAT,
            v);
      }

      if (v < DEFAULT_MIN_PORT) {
        v = DEFAULT_MIN_PORT;
        GST_WARNING_OBJECT (object,
            "Trying to set min-port < 1024. Setting %" G_GUINT32_FORMAT, v);
      }

      self->priv->min_port = v;
      break;
    }
    case PROP_MAX_PORT:{
      guint v = g_value_get_uint (value);

      if (v <= self->priv->min_port) {
        v = self->priv->min_port + 1;
        GST_WARNING_OBJECT (object,
            "Trying to set max-port <= min-port. Setting %" G_GUINT32_FORMAT,
            v);
      }

      if (v > DEFAULT_MAX_PORT) {
        v = DEFAULT_MAX_PORT;
        GST_WARNING_OBJECT (object,
            "Trying to set max-port > 65535. Setting %" G_GUINT32_FORMAT, v);
      }

      self->priv->max_port = v;
      break;
    }
    case PROP_MTU:
      self->priv->mtu = g_value_get_uint (value);
      break;
    case PROP_OFFER_DIR:
      self->priv->offer_dir = g_value_get_enum (value);
      break;
    case PROP_KEYFRAME_MODE:
      g_atomic_int_set (&self->priv->keyframe_mode, g_value_get_int (value));
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, pspec);
      break;
  }

  KMS_ELEMENT_UNLOCK (self);
}

static void
kms_base_rtp_endpoint_get_property (GObject *object,
    guint property_id, GValue *value, GParamSpec *pspec)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (object);

  KMS_ELEMENT_LOCK (self);

  switch (property_id) {
    case PROP_RTCP_MUX:
      g_value_set_boolean (value, self->priv->rtcp_mux);
      break;
    case PROP_RTCP_NACK:
      g_value_set_boolean (value, self->priv->rtcp_nack);
      break;
    case PROP_RTCP_REMB:
      g_value_set_boolean (value, self->priv->rtcp_remb);
      break;
    case PROP_MIN_VIDEO_RECV_BW:
      g_value_set_uint (value, self->priv->min_video_recv_bw);
    case PROP_MIN_VIDEO_SEND_BW:
      g_value_set_uint (value, self->priv->min_video_send_bw);
      break;
    case PROP_MAX_VIDEO_SEND_BW:
      g_value_set_uint (value, self->priv->max_video_send_bw);
      break;
    case PROP_MEDIA_STATE:
      g_value_set_enum (value, self->priv->media_state);
      break;
    case PROP_OFFER_DIR:
      g_value_set_enum (value, self->priv->offer_dir);
      break;
    case PROP_REMB_PARAMS:
      if (self->priv->rl != NULL) {
        GstStructure *params = gst_structure_new_empty ("remb-params");

        GST_DEBUG_OBJECT (self,
            "Get from already created RembLocal and RembRemote");
        kms_remb_local_get_params (self->priv->rl, &params);
        kms_remb_remote_get_params (self->priv->rm, &params);
        g_value_take_boxed (value, params);
      } else if (self->priv->remb_params != NULL) {
        GST_DEBUG_OBJECT (self, "Get from aux structure");
        g_value_set_boxed (value, self->priv->remb_params);
      }
      break;
    case PROP_MIN_PORT:
      g_value_set_uint (value, self->priv->min_port);
      break;
    case PROP_MAX_PORT:
      g_value_set_uint (value, self->priv->max_port);
      break;
    case PROP_MTU:
      g_value_set_uint (value, self->priv->mtu);
      break;
    case PROP_SUPPORT_FEC:
      g_value_set_boolean (value, self->priv->support_fec);
      break;
    case PROP_KEYFRAME_MODE:
      g_value_set_int (value, g_atomic_int_get (&self->priv->keyframe_mode));
      break;
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, property_id, pspec);
      break;
  }

  KMS_ELEMENT_UNLOCK (self);
}

static void
kms_base_rtp_endpoint_dispose (GObject *gobject)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (gobject);
  GHashTable *branches;
  GThreadPool *pool;

  GST_DEBUG_OBJECT (self, "dispose");

  /* Every rtpbin handler was connected with this endpoint as its data, and
   * rtpbin can outlive it: when a pipeline is destroyed with media flowing,
   * GstBin can free the endpoint before the last reference to its rtpbin goes,
   * and rtpbin's own teardown then removes its pads and emits pad-removed. The
   * handler took KMS_ELEMENT_LOCK on the freed endpoint -- a write into freed
   * heap that later aborted KMS in malloc/free or pthread_mutex_lock ("malloc():
   * unsorted double linked list corrupted", exit 133). Nothing may call back
   * into this endpoint once it is being disposed. Cleared so that a second
   * dispose() does not touch a rtpbin GstBin has since released. */
  if (self->priv->rtpbin != NULL) {
    g_signal_handlers_disconnect_by_data (self->priv->rtpbin, self);
    self->priv->rtpbin = NULL;
  }

  if (self->priv->audio_config->ssrc != 0) {
    kms_base_rtp_endpoint_stop_signal (self, AUDIO_RTP_SESSION,
        self->priv->audio_config->ssrc);
    g_signal_emit (G_OBJECT (self), obj_signals[MEDIA_STOP], 0,
        KMS_MEDIA_TYPE_AUDIO, TRUE);
  }

  if (self->priv->video_config->ssrc != 0) {
    kms_base_rtp_endpoint_stop_signal (self, VIDEO_RTP_SESSION,
        self->priv->video_config->ssrc);
    g_signal_emit (G_OBJECT (self), obj_signals[MEDIA_STOP], 0,
        KMS_MEDIA_TYPE_VIDEO, TRUE);
  }

  /* Queued disposals still run, and each worker holds its own reference to
   * the element it was given. Not waiting here is deliberate, and matches
   * KmsAgnosticBin2: a worker calls gst_bin_remove() on this very bin, so
   * blocking dispose on it invites a deadlock. */
  if (self->priv->remove_pool != NULL) {
    g_thread_pool_free (self->priv->remove_pool, FALSE, FALSE);
    self->priv->remove_pool = NULL;
  }

  /* Take the branches and the revive pool out under the lock, so that neither a
   * worker nor a probe can race the assignments. The order matters: clearing
   * recv_branches first is what makes the queued revivals below harmless. */
  KMS_ELEMENT_LOCK (self);
  self->priv->audio_recv = NULL;
  self->priv->video_recv = NULL;
  branches = self->priv->recv_branches;
  self->priv->recv_branches = NULL;
  pool = self->priv->revive_pool;
  self->priv->revive_pool = NULL;
  KMS_ELEMENT_UNLOCK (self);

  /* Let the queued revivals run rather than discarding them: each owns a job
   * that only it can free. Their weak reference to this endpoint is already
   * cleared (we are disposing), so they return immediately; one already
   * running holds a strong reference, which is why dispose is running only
   * after it. Not waiting, for the same reason as the removal pool above -- a
   * worker may be inside gst_bin_add() on this bin. */
  if (pool != NULL) {
    g_thread_pool_free (pool, FALSE, FALSE);
  }

  /* Retire the branches outside the lock: removing a branch's probe takes the
   * pad's object lock, and a probe callback running meanwhile may be in
   * kms_base_rtp_endpoint_queue_revive() waiting for this very lock.
   *
   * Must happen before chaining up: GstBin's dispose destroys the children
   * these branches hold references to. */
  g_clear_pointer (&branches, g_hash_table_destroy);

  g_clear_pointer (&self->priv->audio_pts, kms_pts_tracker_unref);
  g_clear_pointer (&self->priv->video_pts, kms_pts_tracker_unref);

  rtp_media_config_unref (self->priv->audio_config);
  rtp_media_config_unref (self->priv->video_config);

  G_OBJECT_CLASS (kms_base_rtp_endpoint_parent_class)->dispose (gobject);
}

static void
kms_base_rtp_endpoint_destroy_stats (KmsBaseRtpEndpoint *self)
{
  g_hash_table_destroy (self->priv->stats.rtp_stats);
  g_slist_free_full (self->priv->stats.probes,
      (GDestroyNotify) kms_stats_probe_destroy);
  g_hash_table_unref (self->priv->stats.avg_e2e);
}

static void
kms_base_rtp_endpoint_enable_connections_stats (gpointer key,
    gpointer value, gpointer user_data)
{
  kms_base_rtp_session_enable_connections_stats (KMS_BASE_RTP_SESSION (value));
}

static void
kms_base_rtp_endpoint_disable_connections_stats (gpointer key,
    gpointer value, gpointer user_data)
{
  if (KMS_IS_BASE_RTP_SESSION (value)) {
    kms_base_rtp_session_disable_connections_stats (KMS_BASE_RTP_SESSION
        (value));
  }
}

static void
kms_base_rtp_endpoint_finalize (GObject *gobject)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (gobject);
  KmsBaseSdpEndpoint *base_endpoint = KMS_BASE_SDP_ENDPOINT (self);
  GHashTable *sessions;

  GST_DEBUG_OBJECT (self, "finalize");

  kms_base_rtp_endpoint_destroy_stats (self);

  if (self->priv->remb_params != NULL) {
    gst_structure_free (self->priv->remb_params);
  }

  if (self->priv->prot_medias != NULL) {
    kms_list_unref (self->priv->prot_medias);
  }

  kms_remb_local_destroy (self->priv->rl);
  kms_remb_remote_destroy (self->priv->rm);

  sessions = kms_base_sdp_endpoint_get_sessions (base_endpoint);
  g_hash_table_foreach (sessions,
      kms_base_rtp_endpoint_disable_connections_stats, NULL);

  if (self->priv->stats_file) {
    fclose (self->priv->stats_file);
  }

  g_mutex_clear (&self->priv->keyframe_mutex);

  G_OBJECT_CLASS (kms_base_rtp_endpoint_parent_class)->finalize (gobject);
}

typedef struct _KmsRembStats
{
  GstStructure *stats;
  guint session;
} KmsRembStats;

static void
merge_remb_stats (gpointer key, guint *value, KmsRembStats *rs)
{
  guint ssrc = GPOINTER_TO_UINT (key);
  gchar *session_id, *ssrc_id;
  const GstStructure *session_stats, *ssrc_stats;

  session_id = g_strdup_printf ("session-%u", rs->session);
  session_stats = get_structure_from_id (rs->stats, session_id);
  g_free (session_id);

  if (session_stats == NULL) {
    return;
  }

  ssrc_id = g_strdup_printf ("ssrc-%u", ssrc);
  ssrc_stats = get_structure_from_id (session_stats, ssrc_id);
  g_free (ssrc_id);

  if (ssrc_stats == NULL) {
    return;
  }

  gst_structure_set ((GstStructure *) ssrc_stats, "remb", G_TYPE_UINT, *value,
      NULL);
}

static void
kms_base_rtp_endpoint_append_remb_stats (KmsBaseRtpEndpoint *self,
    GstStructure *stats, gchar *selector)
{
  KmsRembStats rs;

  if (g_strcmp0 (selector, VIDEO_STREAM_NAME) != 0) {
    return;
  }

  if (self->priv->rl != NULL) {
    KMS_REMB_BASE_LOCK (self->priv->rl);
    rs.stats = stats;
    rs.session = VIDEO_RTP_SESSION;
    g_hash_table_foreach (KMS_REMB_BASE (self->priv->rl)->remb_stats,
        (GHFunc) merge_remb_stats, &rs);
    KMS_REMB_BASE_UNLOCK (self->priv->rl);
  }

  if (self->priv->rm != NULL) {
    KMS_REMB_BASE_LOCK (self->priv->rm);
    rs.stats = stats;
    rs.session = VIDEO_RTP_SESSION;
    g_hash_table_foreach (KMS_REMB_BASE (self->priv->rm)->remb_stats,
        (GHFunc) merge_remb_stats, &rs);
    KMS_REMB_BASE_UNLOCK (self->priv->rm);
  }
}

static gchar *
kms_element_get_padname_from_id (KmsBaseRtpEndpoint *self, const gchar *id)
{
  gchar *objname, *padname = NULL;

  objname = gst_element_get_name (self);

  if (!g_str_has_prefix (id, objname)) {
    goto end;
  }

  padname =
      g_strndup (id + strlen (objname) + 1, strlen (id) - strlen (objname) - 1);

end:
  g_free (objname);

  return padname;
}

static GstStructure *
kms_element_get_e2e_latency_stats (KmsBaseRtpEndpoint *self, gchar *selector)
{
  gpointer key, value;
  GHashTableIter iter;
  GstStructure *stats;

  stats = gst_structure_new_empty ("e2e-latencies");

  KMS_ELEMENT_LOCK (self);

  g_hash_table_iter_init (&iter, self->priv->stats.avg_e2e);

  while (g_hash_table_iter_next (&iter, &key, &value)) {
    StreamE2EAvgStat *avg = value;
    GstStructure *pad_latency;
    gchar *padname, *id = key;

    if (selector != NULL
        && ((g_strcmp0 (selector, AUDIO_STREAM_NAME) == 0
                && avg->type != KMS_MEDIA_TYPE_AUDIO)
            || (g_strcmp0 (selector, VIDEO_STREAM_NAME) == 0
                && avg->type != KMS_MEDIA_TYPE_VIDEO))) {
      continue;
    }

    padname = kms_element_get_padname_from_id (self, id);

    if (padname == NULL) {
      GST_WARNING_OBJECT (self, "No pad identified by %s", id);
      continue;
    }

    /* Video and audio latencies are measured in nano seconds. They */
    /* are such an small values so there is no harm in casting them */
    /* to uint64 even we might lose a bit of preccision.            */

    pad_latency = gst_structure_new (padname, "type", G_TYPE_STRING,
        (avg->type == KMS_MEDIA_TYPE_AUDIO) ? AUDIO_STREAM_NAME
        : VIDEO_STREAM_NAME, "avg", G_TYPE_UINT64, (guint64) avg->avg, NULL);

    gst_structure_set (stats, padname, GST_TYPE_STRUCTURE, pad_latency, NULL);
    gst_structure_free (pad_latency);
    g_free (padname);
  }

  KMS_ELEMENT_UNLOCK (self);

  return stats;
}

static GstStructure *
kms_base_rtp_endpoint_stats (KmsElement *obj, gchar *selector)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (obj);
  GstStructure *stats, *rtc_stats, *e_stats, *l_stats;

  /* chain up */
  stats = KMS_ELEMENT_CLASS (kms_base_rtp_endpoint_parent_class)
      ->stats (obj, selector);

  rtc_stats = gst_structure_new_empty (KMS_RTP_STRUCT_NAME);
  kms_base_rtp_endpoint_add_rtp_stats (self, rtc_stats, selector);
  kms_base_rtp_endpoint_append_remb_stats (self, rtc_stats, selector);

  gst_structure_set (stats, KMS_RTC_STATISTICS_FIELD, GST_TYPE_STRUCTURE,
      rtc_stats, NULL);
  gst_structure_free (rtc_stats);

  if (!self->priv->stats.enabled) {
    return stats;
  }

  e_stats = kms_stats_get_element_stats (stats);

  if (e_stats == NULL) {
    return stats;
  }

  l_stats = kms_element_get_e2e_latency_stats (self, selector);

  /* Add end to end latency */
  gst_structure_set (e_stats, "e2e-latencies", GST_TYPE_STRUCTURE, l_stats,
      NULL);
  gst_structure_free (l_stats);

  GST_LOG_OBJECT (self, "Stats: %" GST_PTR_FORMAT, stats);

  return stats;
}

static void
kms_base_rtp_endpoint_enable_media_stats (KmsStatsProbe *probe,
    KmsBaseRtpEndpoint *self)
{
  kms_stats_probe_latency_meta_set_valid (probe, TRUE);
}

static void
kms_base_rtp_endpoint_disable_media_stats (KmsStatsProbe *probe,
    KmsBaseRtpEndpoint *self)
{
  kms_stats_probe_remove (probe);
}

static void
kms_base_rtp_endpoint_collect_media_stats (KmsElement *obj, gboolean enable)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (obj);
  KmsBaseSdpEndpoint *base_endpoint = KMS_BASE_SDP_ENDPOINT (self);
  GHashTable *sessions;

  KMS_ELEMENT_LOCK (self);

  sessions = kms_base_sdp_endpoint_get_sessions (base_endpoint);

  self->priv->stats.enabled = enable;

  if (enable) {
    g_slist_foreach (self->priv->stats.probes,
        (GFunc) kms_base_rtp_endpoint_enable_media_stats, self);
    g_hash_table_foreach (sessions,
        kms_base_rtp_endpoint_enable_connections_stats, NULL);
  } else {
    g_slist_foreach (self->priv->stats.probes,
        (GFunc) kms_base_rtp_endpoint_disable_media_stats, self);
    g_hash_table_foreach (sessions,
        kms_base_rtp_endpoint_disable_connections_stats, NULL);
  }

  KMS_ELEMENT_UNLOCK (self);

  KMS_ELEMENT_CLASS (kms_base_rtp_endpoint_parent_class)
      ->collect_media_stats (obj, enable);
}

static void
kms_base_rtp_endpoint_constructed (GObject *gobject)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (gobject);

  gchar *self_name = gst_object_get_name (GST_OBJECT_CAST (self));
  gchar *audio_name = g_strconcat (self_name, "_audio", NULL);
  gchar *video_name = g_strconcat (self_name, "_video", NULL);

  g_free (video_name);
  g_free (audio_name);
  g_free (self_name);
}

static void
kms_base_rtp_endpoint_class_init (KmsBaseRtpEndpointClass *klass)
{
  KmsBaseSdpEndpointClass *base_endpoint_class;
  GstElementClass *gstelement_class;
  KmsElementClass *kmselement_class;
  GObjectClass *object_class;

  object_class = G_OBJECT_CLASS (klass);
  object_class->constructed = kms_base_rtp_endpoint_constructed;
  object_class->dispose = kms_base_rtp_endpoint_dispose;
  object_class->finalize = kms_base_rtp_endpoint_finalize;
  object_class->set_property = kms_base_rtp_endpoint_set_property;
  object_class->get_property = kms_base_rtp_endpoint_get_property;

  kmselement_class = KMS_ELEMENT_CLASS (klass);
  kmselement_class->stats = GST_DEBUG_FUNCPTR (kms_base_rtp_endpoint_stats);
  kmselement_class->collect_media_stats =
      GST_DEBUG_FUNCPTR (kms_base_rtp_endpoint_collect_media_stats);

  gstelement_class = GST_ELEMENT_CLASS (klass);
  gst_element_class_set_details_simple (gstelement_class, "BaseRtpEndpoint",
      "Base/Bin/BaseRtpEndpoints", "Base class for RtpEndpoints",
      "José Antonio Santos Cadenas <santoscadenas@kurento.com>");

  GST_DEBUG_CATEGORY_INIT (GST_CAT_DEFAULT, PLUGIN_NAME, 0, PLUGIN_NAME);

  klass->get_connection_state = kms_base_rtp_endpoint_get_connection_state;
  klass->request_local_key_frame =
      kms_base_rtp_endpoint_request_local_key_frame;

  base_endpoint_class = KMS_BASE_SDP_ENDPOINT_CLASS (klass);
  base_endpoint_class->create_session_internal =
      kms_base_rtp_endpoint_create_session_internal;
  base_endpoint_class->start_transport_send =
      kms_base_rtp_endpoint_start_transport_send;
  base_endpoint_class->connect_input_elements =
      kms_base_rtp_endpoint_connect_input_elements;

  /* Media handler management */
  base_endpoint_class->create_media_handler = kms_base_rtp_create_media_handler;

  base_endpoint_class->configure_media = kms_base_rtp_endpoint_configure_media;

  g_object_class_install_property (object_class, PROP_MEDIA_STATE,
      g_param_spec_enum ("media-state", "Media state", "Media state",
          KMS_TYPE_MEDIA_STATE, KMS_MEDIA_STATE_DISCONNECTED,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class, PROP_OFFER_DIR,
      g_param_spec_enum ("offer-dir", "Offer direction", "Offer direction",
          KMS_TYPE_SDP_DIRECTION, DEFAULT_OFFER_DIR,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class, PROP_RTCP_MUX,
      g_param_spec_boolean ("rtcp-mux", "RTCP mux", "RTCP mux",
          DEFAULT_RTCP_MUX, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class, PROP_RTCP_NACK,
      g_param_spec_boolean ("rtcp-nack", "RTCP NACK", "RTCP NACK",
          DEFAULT_RTCP_NACK, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class, PROP_RTCP_REMB,
      g_param_spec_boolean ("rtcp-remb", "RTCP REMB", "RTCP REMB",
          DEFAULT_RTCP_REMB, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class, PROP_MIN_VIDEO_RECV_BW,
      g_param_spec_uint ("min-video-recv-bandwidth",
          "Minimum video bandwidth for receiving",
          "Minimum video bandwidth for receiving. Unit: kbps(kilobits per second). 0: unlimited",
          0, G_MAXUINT32, MIN_VIDEO_RECV_BW_DEFAULT,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class, PROP_MIN_VIDEO_SEND_BW,
      g_param_spec_uint ("min-video-send-bandwidth",
          "Minimum video bandwidth for sending",
          "Minimum video bandwidth for sending. Unit: kbps(kilobits per second). 0: unlimited",
          0, G_MAXUINT32, MIN_VIDEO_SEND_BW_DEFAULT,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class, PROP_MAX_VIDEO_SEND_BW,
      g_param_spec_uint ("max-video-send-bandwidth",
          "Maximum video bandwidth for sending",
          "Maximum video bandwidth for sending. Unit: kbps(kilobits per second). 0: unlimited",
          0, G_MAXUINT32, MAX_VIDEO_SEND_BW_DEFAULT,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class, PROP_REMB_PARAMS,
      g_param_spec_boxed ("remb-params", "remb params",
          "Set parameters for REMB algorithm", GST_TYPE_STRUCTURE,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class, PROP_MIN_PORT,
      g_param_spec_uint ("min-port", "Minimum port number to be used",
          "Minimum port number to be used", 0, 65535, DEFAULT_MIN_PORT,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class, PROP_MAX_PORT,
      g_param_spec_uint ("max-port", "Maximum port number to be used",
          "Maximum port number to be used", 0, 65535, DEFAULT_MAX_PORT,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class, PROP_MTU,
      g_param_spec_uint ("mtu", "RTP MTU",
          "Maximum Transmission Unit (MTU) used for RTP", 0, G_MAXUINT,
          DEFAULT_MTU, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class, PROP_SUPPORT_FEC,
      g_param_spec_boolean ("support-fec", "Forward error correction supported",
          "Forward error correction supported", FALSE,
          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

  g_object_class_install_property (object_class, PROP_KEYFRAME_MODE,
      g_param_spec_int ("keyframe-mode", "Keyframe mode",
          "How keyframes are requested from the remote video sender: "
          "0 = RTCP only, 1 = SMART (emit keyframe-needed when RTCP cannot or "
          "does not work), 2 = BOTH (RTCP and keyframe-needed every time)",
          KMS_KEYFRAME_MODE_RTCP, KMS_KEYFRAME_MODE_BOTH, DEFAULT_KEYFRAME_MODE,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));

  /* set signals */
  obj_signals[GET_CONNECTION_STATE] = g_signal_new ("get-connection_state",
      G_TYPE_FROM_CLASS (klass), G_SIGNAL_ACTION | G_SIGNAL_RUN_LAST,
      G_STRUCT_OFFSET (KmsBaseRtpEndpointClass, get_connection_state), NULL,
      NULL, __kms_core_marshal_ENUM__STRING, KMS_TYPE_CONNECTION_STATE, 1,
      G_TYPE_STRING);

  obj_signals[CONNECTION_STATE_CHANGED] =
      g_signal_new ("connection-state-changed", G_TYPE_FROM_CLASS (klass),
      G_SIGNAL_RUN_LAST, G_STRUCT_OFFSET (KmsBaseRtpEndpointClass,
          connection_state_changed), NULL, NULL,
      __kms_core_marshal_VOID__STRING_ENUM, G_TYPE_NONE, 2, G_TYPE_STRING,
      KMS_TYPE_CONNECTION_STATE);

  obj_signals[MEDIA_STATE_CHANGED] = g_signal_new ("media-state-changed",
      G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
      G_STRUCT_OFFSET (KmsBaseRtpEndpointClass, media_state_changed), NULL,
      NULL, g_cclosure_marshal_VOID__ENUM, G_TYPE_NONE, 1,
      KMS_TYPE_MEDIA_STATE);

  obj_signals[MEDIA_START] =
      g_signal_new ("media-start", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
      G_STRUCT_OFFSET (KmsBaseRtpEndpointClass, media_start), NULL, NULL,
      __kms_core_marshal_VOID__ENUM_BOOLEAN, G_TYPE_NONE, 2,
      KMS_TYPE_MEDIA_TYPE, G_TYPE_BOOLEAN);

  obj_signals[MEDIA_STOP] =
      g_signal_new ("media-stop", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST,
      G_STRUCT_OFFSET (KmsBaseRtpEndpointClass, media_stop), NULL, NULL,
      __kms_core_marshal_VOID__ENUM_BOOLEAN, G_TYPE_NONE, 2,
      KMS_TYPE_MEDIA_TYPE, G_TYPE_BOOLEAN);

  obj_signals[SIGNAL_REQUEST_LOCAL_KEY_FRAME] =
      g_signal_new ("request-local-key-frame", G_TYPE_FROM_CLASS (klass),
      G_SIGNAL_ACTION | G_SIGNAL_RUN_LAST,
      G_STRUCT_OFFSET (KmsBaseRtpEndpointClass, request_local_key_frame),
      NULL, NULL, __kms_core_marshal_BOOLEAN__VOID, G_TYPE_BOOLEAN, 0);

  obj_signals[DTMF_EVENT_DETECTED] = g_signal_new ("dtmf-event-detected", G_TYPE_FROM_CLASS (klass), G_SIGNAL_RUN_LAST, G_STRUCT_OFFSET (KmsBaseRtpEndpointClass, dtmf_event_detected), // No class offset
      NULL, NULL, __kms_core_marshal_VOID__INT_BOOLEAN_INT_INT_STRING,  // Custom marshaller
      G_TYPE_NONE, 5, G_TYPE_INT,       // number
      G_TYPE_BOOLEAN,           // end
      G_TYPE_INT,               // volume
      G_TYPE_INT,               // duration
      G_TYPE_STRING);           // media_type

  obj_signals[KEYFRAME_NEEDED] =
      g_signal_new ("keyframe-needed", G_TYPE_FROM_CLASS (klass),
      G_SIGNAL_RUN_LAST,
      G_STRUCT_OFFSET (KmsBaseRtpEndpointClass, keyframe_needed), NULL, NULL,
      g_cclosure_marshal_generic, G_TYPE_NONE, 2, G_TYPE_UINT,  /* ssrc */
      G_TYPE_STRING);           /* reason */

  g_type_class_add_private (klass, sizeof (KmsBaseRtpEndpointPrivate));

  stats_files_dir = g_getenv ("KURENTO_GENERATE_RTP_PTS_STATS");
}

static void
kms_base_rtp_endpoint_rtpbin_on_new_ssrc (GstElement *rtpbin,
    guint session, guint ssrc, gpointer user_data)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (user_data);

  KMS_ELEMENT_LOCK (self);

  /* A remote may change its SSRC at any point, so always adopt the latest one
   * rather than latching the first. Nothing is emitted from here: this fires
   * before "pad-added", while the previous branch is still live. */
  switch (session) {
    case AUDIO_RTP_SESSION:
      /* Once a branch is up, pad-added owns this value: it is the one that
       * knows which SSRC actually carries the media. A sibling stream on the
       * same session, such as telephone-event, must not claim it here. */
      if (self->priv->audio_recv != NULL) {
        break;
      }

      if (self->priv->audio_config->ssrc != 0
          && self->priv->audio_config->ssrc != ssrc) {
        GST_INFO_OBJECT (self, "New remote audio SSRC: %u (was %u)", ssrc,
            self->priv->audio_config->ssrc);
      }

      self->priv->audio_config->ssrc = ssrc;
      break;
    case VIDEO_RTP_SESSION:
      if (self->priv->video_recv != NULL) {
        break;
      }

      if (self->priv->video_config->ssrc != 0
          && self->priv->video_config->ssrc != ssrc) {
        GST_INFO_OBJECT (self, "New remote video SSRC: %u (was %u)", ssrc,
            self->priv->video_config->ssrc);
      }

      self->priv->video_config->ssrc = ssrc;
      break;
    default:
      GST_WARNING_OBJECT (self, "No media supported for session %u", session);
  }

  KMS_ELEMENT_UNLOCK (self);
}

static void
kms_base_rtp_endpoint_set_media_state (KmsBaseRtpEndpoint *self,
    guint session, KmsMediaState state)
{
  gboolean actived = FALSE, emit = FALSE;
  KmsMediaState new_state;

  KMS_ELEMENT_LOCK (self);

  actived = state == KMS_MEDIA_STATE_CONNECTED;

  switch (session) {
    case AUDIO_RTP_SESSION:
      self->priv->audio_config->actived = actived;
      break;
    case VIDEO_RTP_SESSION:
      self->priv->video_config->actived = actived;
      break;
    default:
      GST_WARNING_OBJECT (self, "No media supported for session %u", session);
  }

  if (self->priv->audio_config->actived || self->priv->video_config->actived) {
    /* There is still a media connection alive */
    new_state = KMS_MEDIA_STATE_CONNECTED;
  } else {
    new_state = KMS_MEDIA_STATE_DISCONNECTED;
  }

  if (self->priv->media_state != new_state) {
    GST_DEBUG_OBJECT (self, "Media state changed to '%d'", new_state);
    self->priv->media_state = new_state;
    emit = TRUE;
  }

  KMS_ELEMENT_UNLOCK (self);

  if (emit) {
    g_signal_emit (G_OBJECT (self), obj_signals[MEDIA_STATE_CHANGED], 0,
        new_state);
  }
}

static void
kms_base_rtp_endpoint_rtpbin_on_bye_ssrc (GstElement *rtpbin,
    guint session, guint ssrc, gpointer user_data)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (user_data);

  kms_base_rtp_endpoint_set_media_state (self, session,
      KMS_MEDIA_STATE_DISCONNECTED);

  kms_base_rtp_endpoint_stop_signal (self, session, ssrc);
}

static void
kms_base_rtp_endpoint_rtpbin_on_bye_timeout (GstElement *rtpbin,
    guint session, guint ssrc, gpointer user_data)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (user_data);

  kms_base_rtp_endpoint_set_media_state (self, session,
      KMS_MEDIA_STATE_DISCONNECTED);

  kms_base_rtp_endpoint_stop_signal (self, session, ssrc);
}

static void
kms_base_rtp_endpoint_rtpbin_on_ssrc_sdes (GstElement *rtpbin,
    guint session, guint ssrc, gpointer user_data)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (user_data);
  KmsMediaType media;

  KMS_ELEMENT_LOCK (self);

  if (ssrc != self->priv->audio_config->ssrc
      && ssrc != self->priv->video_config->ssrc) {
    /* SDES for an SSRC we are not currently receiving media for. Normal while
     * a remote is switching SSRC, or when it describes more than one source. */
    GST_DEBUG_OBJECT (self, "SDES for non-current SSRC %u, ignoring", ssrc);
    KMS_ELEMENT_UNLOCK (self);
    return;
  }

  KMS_ELEMENT_UNLOCK (self);

  switch (session) {
    case AUDIO_RTP_SESSION:
      media = KMS_MEDIA_TYPE_AUDIO;
      break;
    case VIDEO_RTP_SESSION:
      media = KMS_MEDIA_TYPE_VIDEO;
      break;
    default:
      GST_WARNING_OBJECT (self, "No media supported for session %u", session);
      return;
  }

  g_signal_emit (G_OBJECT (self), obj_signals[MEDIA_START], 0, media, FALSE);
}

static void
kms_base_rtp_endpoint_rtpbin_on_timeout (GstElement *rtpbin,
    guint session, guint ssrc, gpointer user_data)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (user_data);

  kms_base_rtp_endpoint_set_media_state (self, session,
      KMS_MEDIA_STATE_DISCONNECTED);
}

static void
kms_base_rtp_endpoint_rtpbin_on_ssrc_active (GstElement *rtpbin,
    guint session, guint ssrc, gpointer user_data)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (user_data);

  kms_base_rtp_endpoint_set_media_state (self, session,
      KMS_MEDIA_STATE_CONNECTED);
}

static GstElement *
kms_base_rtp_endpoint_create_aux_element (KmsBaseRtpEndpoint *self,
    guint session, GSList *elements)
{
  GstElement *aux, *input, *output, *prev;
  GstPad *pad, *target_pad;
  gchar *padname;
  GSList *l;

  aux = gst_bin_new (NULL);
  input = output = prev = NULL;

  for (l = elements; l != NULL; l = g_slist_next (l)) {
    GstElement *e = l->data;

    gst_bin_add (GST_BIN (aux), e);

    if (prev != NULL) {
      gst_element_link (prev, e);
    }

    prev = e;

    if (input == NULL) {
      input = e;
    }

    output = l->data;
  }

  /* Consfigure sink pad */
  target_pad = gst_element_get_static_pad (input, "sink");
  padname = g_strdup_printf ("sink_%u", session);
  pad = gst_ghost_pad_new (padname, target_pad);
  gst_element_add_pad (aux, pad);
  g_object_unref (target_pad);
  g_free (padname);

  /* Consfigure src pad */
  target_pad = gst_element_get_static_pad (output, "src");
  padname = g_strdup_printf ("src_%u", session);
  pad = gst_ghost_pad_new (padname, target_pad);
  gst_element_add_pad (aux, pad);
  g_object_unref (target_pad);
  g_free (padname);

  return aux;
}

static GstElement *
kms_base_rtp_endpoint_create_aux_receiver (KmsBaseRtpEndpoint *self,
    guint session, ExtData *edata)
{
  GSList *list = NULL;
  GstElement *e = NULL;

  if (edata->ulpfec_pt == 0 && edata->red_pt == 0) {
    GST_DEBUG_OBJECT (self, "Session '%u' neither supports ulpfec nor red",
        session);
    return NULL;
  }

  if (edata->ulpfec_pt != 0) {
    e = gst_element_factory_make ("ulpfecdec", NULL);
    g_object_set (e, "pt", edata->ulpfec_pt, NULL);
    list = g_slist_prepend (list, e);
  }

  if (edata->red_pt != 0) {
    e = gst_element_factory_make ("reddec", NULL);
    g_object_set (e, "pt", edata->red_pt, NULL);
    list = g_slist_prepend (list, e);
  }

  e = kms_base_rtp_endpoint_create_aux_element (self, session, list);

  g_slist_free (list);

  return e;
}

static GstElement *
kms_base_rtp_endpoint_rtpbin_request_aux_receiver (GstElement *rtpbin,
    guint session, gpointer user_data)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (user_data);
  GstElement *receiver = NULL;
  gchar *media_str;
  ExtData *edata;

  if (session == AUDIO_RTP_SESSION) {
    media_str = AUDIO_STREAM_NAME;
  } else if (session == VIDEO_RTP_SESSION) {
    media_str = VIDEO_STREAM_NAME;
  } else {
    GST_DEBUG_OBJECT (self, "No aux receiver required for session %u", session);
    return NULL;
  }

  KMS_ELEMENT_LOCK (self);

  edata = kms_list_lookup (self->priv->prot_medias, media_str);

  if (edata != NULL) {
    receiver = kms_base_rtp_endpoint_create_aux_receiver (self, session, edata);
  } else {
    GST_DEBUG_OBJECT (self, "Session '%u' not protected", session);
  }

  KMS_ELEMENT_UNLOCK (self);

  return receiver;
}

static GstElement *
kms_base_rtp_endpoint_create_aux_sender (KmsBaseRtpEndpoint *self,
    guint session, ExtData *edata)
{
  GSList *list = NULL;
  GstElement *e;

  e = gst_element_factory_make ("rtprtxqueue", NULL);
  g_object_set (e, "max-size-packets", RTP_RTX_SIZE, NULL);
  list = g_slist_prepend (list, e);

  if (edata == NULL) {
    GST_DEBUG_OBJECT (self, "Session '%u' not protected", session);
    goto end;
  }

  if (edata->red_pt != 0) {
    e = gst_element_factory_make ("redenc", NULL);
    g_object_set (e, "pt", edata->red_pt, NULL);
    list = g_slist_prepend (list, e);
  }

  if (edata->ulpfec_pt != 0) {
    e = gst_element_factory_make ("ulpfecenc", NULL);
    /* FIXME: Chrome does not seem to work well with FEC packages generated */
    /* in our side. Uncomment this when this issue is fixed.                */
    //    g_object_set (e, "pt", edata->ulpfec_pt, NULL);
    list = g_slist_prepend (list, e);
  }

end:
  e = kms_base_rtp_endpoint_create_aux_element (self, session, list);

  g_slist_free (list);

  return e;
}

static GstElement *
kms_base_rtp_endpoint_rtpbin_request_aux_sender (GstElement *rtpbin,
    guint session, gpointer user_data)
{
  KmsBaseRtpEndpoint *self = KMS_BASE_RTP_ENDPOINT (user_data);
  GstElement *sender = NULL;
  gchar *media_str;
  ExtData *edata;

  if (session == AUDIO_RTP_SESSION) {
    media_str = AUDIO_STREAM_NAME;
  } else if (session == VIDEO_RTP_SESSION) {
    media_str = VIDEO_STREAM_NAME;
  } else {
    GST_DEBUG_OBJECT (self, "No aux receiver required for session %u", session);
    return NULL;
  }

  KMS_ELEMENT_LOCK (self);

  edata = kms_list_lookup (self->priv->prot_medias, media_str);

  sender = kms_base_rtp_endpoint_create_aux_sender (self, session, edata);

  KMS_ELEMENT_UNLOCK (self);

  return sender;
}

static void
kms_base_rtp_endpoint_init_stats (KmsBaseRtpEndpoint *self)
{
  self->priv->stats.enabled = FALSE;
  self->priv->stats.rtp_stats = g_hash_table_new_full (g_direct_hash,
      g_direct_equal, NULL, (GDestroyNotify) rtp_session_stats_destroy);
  self->priv->stats.avg_e2e = g_hash_table_new_full (g_str_hash, g_str_equal,
      g_free, (GDestroyNotify) kms_ref_struct_unref);
}

static gboolean
is_fec_supported ()
{
  GstPlugin *plugin = NULL;
  gboolean supported;

  plugin = gst_plugin_load_by_name ("kmsfec");

  supported = plugin != NULL;

  g_clear_object (&plugin);

  return supported;
}

static void
kms_base_rtp_endpoint_init (KmsBaseRtpEndpoint *self)
{
  self->priv = KMS_BASE_RTP_ENDPOINT_GET_PRIVATE (self);

  self->priv->support_fec = is_fec_supported ();

  self->priv->prot_medias = kms_list_new_full (g_str_equal, g_free,
      (GDestroyNotify) kms_ref_struct_unref);

  self->priv->rtcp_mux = DEFAULT_RTCP_MUX;
  self->priv->rtcp_nack = DEFAULT_RTCP_NACK;
  self->priv->rtcp_remb = DEFAULT_RTCP_REMB;

  self->priv->min_video_recv_bw = MIN_VIDEO_RECV_BW_DEFAULT;
  self->priv->min_video_send_bw = MIN_VIDEO_SEND_BW_DEFAULT;
  self->priv->max_video_send_bw = MAX_VIDEO_SEND_BW_DEFAULT;

  self->priv->rtpbin = gst_element_factory_make ("rtpbin", NULL);
  g_assert (self->priv->rtpbin);
  if (!self->priv->rtpbin) {
    GST_ERROR_OBJECT (self, "RTP plugin not available: rtpbin");
    return;
  }

  g_signal_connect (self->priv->rtpbin, "request-pt-map",
      G_CALLBACK (kms_base_rtp_endpoint_rtpbin_request_pt_map), self);

  g_signal_connect (self->priv->rtpbin, "pad-added",
      G_CALLBACK (kms_base_rtp_endpoint_rtpbin_pad_added), self);
  g_signal_connect (self->priv->rtpbin, "pad-removed",
      G_CALLBACK (kms_base_rtp_endpoint_rtpbin_pad_removed), self);

  g_signal_connect (self->priv->rtpbin, "on-new-ssrc",
      G_CALLBACK (kms_base_rtp_endpoint_rtpbin_on_new_ssrc), self);
  g_signal_connect (self->priv->rtpbin, "on-ssrc-sdes",
      G_CALLBACK (kms_base_rtp_endpoint_rtpbin_on_ssrc_sdes), self);

  // Signals that affect the MediaState property
  g_signal_connect (self->priv->rtpbin, "on-bye-ssrc",
      G_CALLBACK (kms_base_rtp_endpoint_rtpbin_on_bye_ssrc), self);
  g_signal_connect (self->priv->rtpbin, "on-bye-timeout",
      G_CALLBACK (kms_base_rtp_endpoint_rtpbin_on_bye_timeout), self);
  g_signal_connect (self->priv->rtpbin, "on-timeout",
      G_CALLBACK (kms_base_rtp_endpoint_rtpbin_on_timeout), self);
  g_signal_connect (self->priv->rtpbin, "on-ssrc-active",
      G_CALLBACK (kms_base_rtp_endpoint_rtpbin_on_ssrc_active), self);

  g_signal_connect (self->priv->rtpbin, "new-jitterbuffer",
      G_CALLBACK (kms_base_rtp_endpoint_rtpbin_new_jitterbuffer), self);

  g_signal_connect (self->priv->rtpbin, "request-aux-receiver",
      G_CALLBACK (kms_base_rtp_endpoint_rtpbin_request_aux_receiver), self);
  g_signal_connect (self->priv->rtpbin, "request-aux-sender",
      G_CALLBACK (kms_base_rtp_endpoint_rtpbin_request_aux_sender), self);

  g_object_set (self, "accept-eos", FALSE, NULL);

  gst_bin_add (GST_BIN (self), self->priv->rtpbin);

  self->priv->audio_config = rtp_media_config_new ();
  self->priv->video_config = rtp_media_config_new ();

  /* The key is the branch's own pad_name, freed with the branch itself */
  self->priv->recv_branches = g_hash_table_new_full (g_str_hash, g_str_equal,
      NULL, (GDestroyNotify) kms_recv_branch_retire);
  self->priv->audio_recv = NULL;
  self->priv->video_recv = NULL;

  self->priv->remove_pool =
      g_thread_pool_new (kms_base_rtp_endpoint_remove_element_async, NULL, -1,
      FALSE, NULL);

  /* One thread: revivals must be serialized. Two running at once for the same
   * media could both pass the silence check before either claimed it. */
  /* No user_data: each job carries a weak reference to the endpoint instead,
   * since jobs can outlive it (see KmsReviveJob). */
  self->priv->revive_pool =
      g_thread_pool_new (kms_base_rtp_endpoint_revive_branch_async, NULL, 1,
      FALSE, NULL);

  self->priv->audio_recv_last_ms = kms_base_rtp_endpoint_now_ms ();
  self->priv->video_recv_last_ms = kms_base_rtp_endpoint_now_ms ();

  self->priv->audio_pts = kms_pts_tracker_new ();
  self->priv->video_pts = kms_pts_tracker_new ();

  kms_base_rtp_endpoint_init_stats (self);

  self->priv->min_port = DEFAULT_MIN_PORT;
  self->priv->max_port = DEFAULT_MAX_PORT;

  self->priv->mtu = DEFAULT_MTU;

  self->priv->offer_dir = DEFAULT_OFFER_DIR;

  self->priv->keyframe_mode = DEFAULT_KEYFRAME_MODE;
  g_mutex_init (&self->priv->keyframe_mutex);
}

GObject *
kms_base_rtp_endpoint_get_internal_session (KmsBaseRtpEndpoint *self,
    guint session_id)
{
  GstElement *rtpbin = self->priv->rtpbin;      // GstRtpBin*
  GObject *rtpsession = NULL;   // RTPSession* from GstRtpBin->GstRtpSession

  g_signal_emit_by_name (rtpbin, "get-internal-session", session_id,
      &rtpsession);
  if (rtpsession == NULL) {
    GST_WARNING_OBJECT (self, "GstRtpBin: No RTP session, id: %u", session_id);
  }

  return rtpsession;
}

static void
kms_i_rtp_session_manager_interface_init (KmsIRtpSessionManagerInterface *iface)
{
  iface->request_rtp_sink = kms_base_rtp_endpoint_request_rtp_sink;
  iface->request_rtp_src = kms_base_rtp_endpoint_request_rtp_src;
  iface->request_rtcp_sink = kms_base_rtp_endpoint_request_rtcp_sink;
  iface->request_rtcp_src = kms_base_rtp_endpoint_request_rtcp_src;
}
