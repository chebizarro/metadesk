/*
 * metadesk — packet.h
 * Wire format encode/decode for frame channel packets.
 * See spec §3.1 for packet structure.
 */
#ifndef MD_PACKET_H
#define MD_PACKET_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Protocol version */
#define MD_PROTOCOL_VERSION 1

/* Packet header size in bytes (little-endian on wire) */
#define MD_PACKET_HEADER_SIZE 16
#define MD_VIDEO_CHUNKS_TOKEN "video_chunks_v1"
#define MD_VIDEO_CHUNK_PREFIX 8u
#define MD_VIDEO_CHUNK_MAX 8192u /* including prefix; fits one TLS record */
#define MD_VIDEO_CHUNK_FRAME_MAX (16u * 1024u * 1024u)

struct AVBufferRef;

typedef struct {
    uint8_t *data;
    struct AVBufferRef *buffer;
    uint32_t size, received;
} MdVideoAssembly;

/* Prefix is frame size and byte offset. An all-zero prefix aborts an
 * in-progress frame. Accept only one strictly contiguous partial frame. */
void md_video_chunk_prefix(uint8_t *p, uint32_t size, uint32_t offset);
void md_video_assembly_clear(MdVideoAssembly *a);
/* Returns 1 for a completed frame (ownership remains in a), 0 for a
 * partial frame or explicit abort, -1 for invalid input. */
int md_video_assembly_add(MdVideoAssembly *a, const uint8_t *p, uint32_t len);

/* Optional allocator supplies padded, reference-counted frame storage. */
int md_video_assembly_add_ref(MdVideoAssembly *a, const uint8_t *p, uint32_t len,
                             struct AVBufferRef *(*alloc)(void *, size_t), void *opaque);

/* Packet types — spec §3.1 */
typedef enum {
    MD_PKT_VIDEO_FRAME   = 0x01,
    MD_PKT_ACTION        = 0x02,
    MD_PKT_UI_TREE       = 0x03,
    MD_PKT_UI_TREE_DELTA = 0x04,
    MD_PKT_SCREENSHOT    = 0x05, /* reserved */
    MD_PKT_INPUT         = 0x06,  /* raw human mouse/keyboard (client→host);
                                   * payload: input_event.h, frame-tagged */
    MD_PKT_CLIPBOARD = 0x23, /* bound stream, <=64 KiB valid UTF-8, no NUL */
    MD_PKT_VIDEO_CHUNK = 0x26, /* host → viewer, only with video_chunks_v1 */
    MD_PKT_FEATURE_AVAILABILITY = 0x25, /* host → viewer, feature_wire.h snapshot */
    MD_PKT_FEATURE = 0x24,   /* negotiated feature_wire.h envelope */
    MD_PKT_SESSION_CONTROL = 0x21, /* bound client control, <=8 KiB JSON */
    MD_PKT_SESSION_STATE = 0x22,   /* host applied state, <=8 KiB JSON */
    MD_PKT_PING          = 0x10,
    MD_PKT_PONG          = 0x11,
    MD_PKT_SESSION_INFO  = 0x20, /* first packet: session_bind proof (<=8 KiB);
                                 * host ACK: secret-free session_accept */
} MdPacketType;

/* 16-byte packet header (little-endian) */
typedef struct {
    uint8_t  version;       /* protocol version, currently 1       */
    uint8_t  type;          /* MdPacketType enum                   */
    uint16_t flags;         /* reserved, set to 0                  */
    uint32_t payload_len;   /* bytes following this header          */
    uint32_t sequence;      /* monotonic sequence number            */
    uint32_t timestamp_ms;  /* capture timestamp (ms since epoch)   */
} MdPacketHeader;

/*
 * Write header to wire buffer. buf must be >= MD_PACKET_HEADER_SIZE bytes.
 * Returns bytes written (always MD_PACKET_HEADER_SIZE) or -1 on error.
 */
int md_packet_header_write(const MdPacketHeader *hdr, uint8_t *buf, size_t buf_len);

/*
 * Read header from wire buffer.
 * Returns 0 on success, -1 on error (buffer too small, bad version).
 */
int md_packet_header_read(MdPacketHeader *hdr, const uint8_t *buf, size_t buf_len);

/*
 * Encode a complete packet (header + payload) into buf.
 * Returns total bytes written, or -1 on error.
 */
int md_packet_encode(uint8_t type, uint32_t seq, uint32_t ts_ms,
                     const uint8_t *payload, uint32_t payload_len,
                     uint8_t *buf, size_t buf_len);

/*
 * Decode a packet from buf. Fills hdr and sets *payload to point
 * into buf at the payload offset. Returns 0 on success, -1 on error.
 */
int md_packet_decode(const uint8_t *buf, size_t buf_len,
                     MdPacketHeader *hdr, const uint8_t **payload);

#ifdef __cplusplus
}
#endif

#endif /* MD_PACKET_H */
