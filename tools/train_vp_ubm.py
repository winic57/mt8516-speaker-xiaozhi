"""Offline UBM trainer matching src/voiceprint.cpp GMM-UBM math (ignored artifact)."""
import math, struct, sys
import numpy as np

K, D = 32, 39
MAGIC, VER = 0x314D4255, 1  # "UBM1"

def read_db(path):
    b = open(path, 'rb').read()
    magic, ver, n, dim = struct.unpack_from('<4I', b, 0)
    assert (magic, ver, dim) == (0x31505658, 1, D)
    off = 16
    out = []
    for _ in range(n):
        nl, = struct.unpack_from('<I', b, off); off += 4
        name = b[off:off+nl].decode('utf8'); off += nl
        nf, = struct.unpack_from('<I', b, off); off += 4
        arr = np.frombuffer(b, dtype='<f4', count=nf*D, offset=off).reshape(nf, D).copy(); off += nf*D*4
        out.append((name, arr))
    assert off == len(b)
    return out

def train_ubm(X):
    T = X.shape[0]
    mask = (1 << 64) - 1
    s = 0x1234567
    def nxt():
        nonlocal s
        s ^= (s << 13) & mask; s &= mask
        s ^= s >> 7
        s ^= (s << 17) & mask; s &= mask
        return s
    def uni():
        return (nxt() >> 11) * (1.0 / 9007199254740992.0)
    idx = [nxt() % T]
    mind = np.full(T, 1e300)
    for _ in range(1, K):
        c = X[idx[-1]]
        d = np.sum((X - c) ** 2, axis=1)
        mind = np.minimum(mind, d)
        total = float(mind.sum()); r = uni() * total; acc = 0.0; pick = T - 1
        for t in range(T):
            acc += float(mind[t])
            if acc >= r:
                pick = t; break
        idx.append(pick)
    mu = X[idx].astype(np.float32).copy()
    for _ in range(5):
        d = ((X[:, None, :] - mu[None, :, :]) ** 2).sum(axis=2)
        lab = d.argmin(axis=1)
        for k in range(K):
            m = lab == k
            if m.any(): mu[k] = X[m].astype(np.float64).mean(axis=0).astype(np.float32)
    w = np.full(K, 1.0 / K, dtype=np.float32)
    var = np.full((K, D), 0.5, dtype=np.float32)
    const = D * math.log(2.0 * math.pi)
    for _ in range(12):
        v = np.maximum(var.astype(np.float64), 1e-4)
        inv = 1.0 / v
        logdet = np.log(v).sum(axis=1)
        logw = np.log(np.maximum(w.astype(np.float64), 1e-12))
        # (T,K): diagonal gaussian log components
        diff = X[:, None, :].astype(np.float64) - mu[None, :, :].astype(np.float64)
        s = (diff * diff * inv[None, :, :]).sum(axis=2)
        lg = logw[None, :] - 0.5 * (s + logdet[None, :] + const)
        mx = lg.max(axis=1, keepdims=True)
        p = np.exp(lg - mx); p /= p.sum(axis=1, keepdims=True)
        nk = p.sum(axis=0)
        w = (nk / T).astype(np.float32)
        n = nk + 1e-8
        mu = ((p.T @ X.astype(np.float64)) / n[:, None]).astype(np.float32)
        var_new = np.empty((K, D), dtype=np.float64)
        for k in range(K):
            df = X.astype(np.float64) - mu[k].astype(np.float64)
            var_new[k] = ((p[:, k:k+1] * df * df).sum(axis=0)) / n[k]
        var = np.maximum(var_new, 0.05).astype(np.float32)
    return w, mu, var

def avg_ll(X, w, mu, var):
    v = np.maximum(var.astype(np.float64), 1e-4); inv = 1.0 / v
    logdet = np.log(v).sum(axis=1)
    logw = np.log(np.maximum(w.astype(np.float64), 1e-12))
    diff = X[:, None, :].astype(np.float64) - mu[None, :, :].astype(np.float64)
    s = (diff * diff * inv[None, :, :]).sum(axis=2)
    lg = logw[None, :] - 0.5 * (s + logdet[None, :] + D * math.log(2.0 * math.pi))
    mx = lg.max(axis=1)
    ll = mx + np.log(np.exp(lg - mx[:, None]).sum(axis=1))
    return float(ll.mean())

if __name__ == '__main__':
    host, real, out = sys.argv[1:4]
    spks = read_db(host)
    X = np.concatenate([x for _, x in spks]).astype(np.float32)
    print('train frames', X.shape, 'speakers', [n for n, _ in spks])
    w, mu, var = train_ubm(X)
    print('UBM w sum', float(w.sum()), 'w range', float(w.min()), float(w.max()), 'var range', float(var.min()), float(var.max()))
    with open(out, 'wb') as f:
        f.write(struct.pack('<4I', MAGIC, VER, K, D))
        f.write(w.astype('<f4').tobytes()); f.write(mu.astype('<f4').tobytes()); f.write(var.astype('<f4').tobytes())
    print('wrote', out)
    # MAP adaptation diagnostic against the real enrolled frames.
    r = read_db(real)
    for name, R in r:
        v = np.maximum(var.astype(np.float64), 1e-4); inv = 1.0 / v
        logdet = np.log(v).sum(axis=1); logw = np.log(np.maximum(w.astype(np.float64), 1e-12))
        diff = R[:, None, :].astype(np.float64) - mu[None, :, :].astype(np.float64)
        s = (diff * diff * inv[None, :, :]).sum(axis=2)
        lg = logw[None, :] - 0.5 * (s + logdet[None, :] + D * math.log(2.0 * math.pi))
        mx = lg.max(axis=1, keepdims=True); post = np.exp(lg - mx); post /= post.sum(axis=1, keepdims=True)
        nk = post.sum(axis=0); n = nk + 1e-8; alpha = nk / (nk + 10.0)
        wsum = 0.0
        for k in range(K): wsum += alpha[k] * (nk[k] / len(R)) + (1.0 - alpha[k]) * w[k]
        mw = np.empty(K, dtype=np.float32); mmu = np.empty((K, D), dtype=np.float32)
        for k in range(K):
            wk = alpha[k] * (nk[k] / len(R)) + (1.0 - alpha[k]) * w[k]
            mw[k] = max(wk / max(wsum, 1e-12), 1e-8)
            emp = (post[:, k:k+1] * R.astype(np.float64)).sum(axis=0) / n[k]
            mmu[k] = (alpha[k] * emp + (1.0 - alpha[k]) * mu[k].astype(np.float64)).astype(np.float32)
        ll_ubm = avg_ll(R, w, mu, var); ll_spk = avg_ll(R, mw, mmu, var)
        print('REAL', name, 'frames', len(R), 'LL_ubm', round(ll_ubm, 4), 'LL_spk', round(ll_spk, 4), 'self_LLR', round(ll_spk - ll_ubm, 4))
