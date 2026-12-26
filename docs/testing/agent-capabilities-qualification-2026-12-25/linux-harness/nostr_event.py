#!/usr/bin/env python3
"""Disposable-key signer for the installed-package smoke (md-72z1.37).

Pure-stdlib BIP-340 Schnorr signatures and NIP-44 v2 encryption, enough to
publish a host's own kind-30000 metadesk allowlist with a feature grant. The
installed host is the oracle: it loads the list only if the signature
verifies and the NIP-44 payload decrypts. Test keys only; not constant time.
"""
import base64
import hashlib
import hmac
import json
import os
import struct

P = 2**256 - 2**32 - 977
N = 0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141
G = (0x79BE667EF9DCBBAC55A06295CE870B07029BFCDB2DCE28D959F2815B16F81798,
     0x483ADA7726A3C4655DA4FBFC0E1108A8FD17B448A68554199C47D08FFB10D4B8)


def _add(a, b):
    if a is None:
        return b
    if b is None:
        return a
    if a[0] == b[0] and (a[1] + b[1]) % P == 0:
        return None
    if a == b:
        lam = 3 * a[0] * a[0] * pow(2 * a[1], -1, P) % P
    else:
        lam = (b[1] - a[1]) * pow(b[0] - a[0], -1, P) % P
    x = (lam * lam - a[0] - b[0]) % P
    return x, (lam * (a[0] - x) - a[1]) % P


def _mul(point, k):
    result = None
    while k:
        if k & 1:
            result = _add(result, point)
        point = _add(point, point)
        k >>= 1
    return result


def _lift_x(x):
    y = pow((pow(x, 3, P) + 7) % P, (P + 1) // 4, P)
    if (y * y - pow(x, 3, P) - 7) % P:
        raise ValueError('not on curve')
    return x, y if y % 2 == 0 else P - y


def _tagged(tag, data):
    digest = hashlib.sha256(tag.encode()).digest()
    return hashlib.sha256(digest + digest + data).digest()


def pubkey(secret):
    return _mul(G, int.from_bytes(secret, 'big'))[0].to_bytes(32, 'big')


def schnorr_sign(secret, message, aux=None):
    d0 = int.from_bytes(secret, 'big')
    point = _mul(G, d0)
    d = d0 if point[1] % 2 == 0 else N - d0
    aux = os.urandom(32) if aux is None else aux
    t = (d ^ int.from_bytes(_tagged('BIP0340/aux', aux), 'big')).to_bytes(32, 'big')
    px = point[0].to_bytes(32, 'big')
    k0 = int.from_bytes(_tagged('BIP0340/nonce', t + px + message), 'big') % N
    r = _mul(G, k0)
    k = k0 if r[1] % 2 == 0 else N - k0
    rx = r[0].to_bytes(32, 'big')
    e = int.from_bytes(_tagged('BIP0340/challenge', rx + px + message), 'big') % N
    return rx + ((k + e * d) % N).to_bytes(32, 'big')


def _rotl(v, c):
    return ((v << c) & 0xFFFFFFFF) | (v >> (32 - c))


def _chacha20(key, nonce, data):
    const = struct.unpack('<4I', b'expand 32-byte k')
    k = struct.unpack('<8I', key)
    n = struct.unpack('<3I', nonce)
    out = bytearray()
    for block in range((len(data) + 63) // 64):
        state = [*const, *k, block, *n]
        x = state[:]
        for _ in range(10):
            for a, b, c, d in ((0, 4, 8, 12), (1, 5, 9, 13), (2, 6, 10, 14), (3, 7, 11, 15),
                               (0, 5, 10, 15), (1, 6, 11, 12), (2, 7, 8, 13), (3, 4, 9, 14)):
                x[a] = (x[a] + x[b]) & 0xFFFFFFFF; x[d] = _rotl(x[d] ^ x[a], 16)
                x[c] = (x[c] + x[d]) & 0xFFFFFFFF; x[b] = _rotl(x[b] ^ x[c], 12)
                x[a] = (x[a] + x[b]) & 0xFFFFFFFF; x[d] = _rotl(x[d] ^ x[a], 8)
                x[c] = (x[c] + x[d]) & 0xFFFFFFFF; x[b] = _rotl(x[b] ^ x[c], 7)
        stream = struct.pack('<16I', *((x[i] + state[i]) & 0xFFFFFFFF for i in range(16)))
        chunk = data[block * 64:(block + 1) * 64]
        out += bytes(a ^ b for a, b in zip(chunk, stream))
    return bytes(out)


def conversation_key(secret, peer_x):
    shared = _mul(_lift_x(int.from_bytes(peer_x, 'big')), int.from_bytes(secret, 'big'))
    return hmac.new(b'nip44-v2', shared[0].to_bytes(32, 'big'), hashlib.sha256).digest()


def _padded_len(length):
    if length <= 32:
        return 32
    power = 1 << (length - 1).bit_length()
    chunk = 32 if power <= 256 else power // 8
    return chunk * ((length - 1) // chunk + 1)


def nip44_encrypt(conv_key, plaintext, nonce=None):
    nonce = os.urandom(32) if nonce is None else nonce
    # HKDF-Expand(conv_key, nonce, 76): three SHA-256 blocks.
    okm, block = b'', b''
    for i in range(1, 4):
        block = hmac.new(conv_key, block + nonce + bytes([i]), hashlib.sha256).digest()
        okm += block
    raw = plaintext.encode()
    if not 1 <= len(raw) <= 65535:
        raise ValueError('NIP-44 plaintext size')
    padded = struct.pack('>H', len(raw)) + raw + bytes(_padded_len(len(raw)) - len(raw))
    cipher = _chacha20(okm[:32], okm[32:44], padded)
    mac = hmac.new(okm[44:76], nonce + cipher, hashlib.sha256).digest()
    return base64.b64encode(b'\x02' + nonce + cipher + mac).decode()


def nip44_decrypt(conv_key, payload):
    data = base64.b64decode(payload, validate=True)
    if len(data) < 99 or data[0] != 2:
        raise ValueError('unsupported NIP-44 payload')
    nonce, cipher, mac = data[1:33], data[33:-32], data[-32:]
    okm, block = b'', b''
    for i in range(1, 4):
        block = hmac.new(conv_key, block + nonce + bytes([i]), hashlib.sha256).digest()
        okm += block
    if not hmac.compare_digest(mac, hmac.new(okm[44:76], nonce + cipher, hashlib.sha256).digest()):
        raise ValueError('NIP-44 MAC mismatch')
    padded = _chacha20(okm[:32], okm[32:44], cipher)
    length = struct.unpack('>H', padded[:2])[0]
    if not length or len(padded) != 2 + _padded_len(length):
        raise ValueError('NIP-44 padding')
    return padded[2:2 + length].decode()


def sign_event(secret, kind, tags, content, created_at):
    pub = pubkey(secret).hex()
    serial = json.dumps([0, pub, created_at, kind, tags, content],
                        separators=(',', ':'), ensure_ascii=False)
    event_id = hashlib.sha256(serial.encode()).digest()
    return {'id': event_id.hex(), 'pubkey': pub, 'created_at': created_at, 'kind': kind,
            'tags': tags, 'content': content, 'sig': schnorr_sign(secret, event_id).hex()}


def allowlist(host_secret, client_pub, created_at, features='v1:screenshot'):
    """The host's own metadesk-allowlist: the client gets agent plus FEATURES."""
    host_pub = pubkey(host_secret).hex()
    members = [['p', client_pub], ['metadesk-caps', client_pub, 'v1:agent'],
               ['p', host_pub], ['metadesk-caps', host_pub, 'v1:video'],
               ['metadesk-features', client_pub, features]]
    content = nip44_encrypt(conversation_key(host_secret, bytes.fromhex(host_pub)), json.dumps(members))
    return sign_event(host_secret, 30000, [['d', 'metadesk-allowlist'], ['metadesk-acl', 'features-v1']],
                      content, created_at)
