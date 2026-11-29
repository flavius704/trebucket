// SPDX-License-Identifier: EUPL-1.2
#include <functional>

#include "hash.h"

#include <QCryptographicHash>
#include <QFile>

#include <xxhash.h>

namespace tb {

Hasher::Hasher() : m_state(XXH3_createState()) { XXH3_128bits_reset(static_cast<XXH3_state_t *>(m_state)); }
Hasher::~Hasher() { XXH3_freeState(static_cast<XXH3_state_t *>(m_state)); }

void Hasher::add(const void *data, size_t len)
{
    XXH3_128bits_update(static_cast<XXH3_state_t *>(m_state), data, len);
}

QByteArray Hasher::hex() const
{
    const XXH128_hash_t h = XXH3_128bits_digest(static_cast<XXH3_state_t *>(m_state));
    XXH128_canonical_t c;
    XXH128_canonicalFromHash(&c, h);
    return QByteArray(reinterpret_cast<const char *>(c.digest), sizeof(c.digest)).toHex();
}

QByteArray hashFile(const QString &path, QString *err)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (err)
            *err = QStringLiteral("cannot read %1: %2").arg(path, f.errorString());
        return QByteArray();
    }
    Hasher h;
    QByteArray buf(1 << 20, Qt::Uninitialized);
    for (;;) {
        const qint64 n = f.read(buf.data(), buf.size());
        if (n < 0) {
            if (err)
                *err = QStringLiteral("cannot read %1: %2").arg(path, f.errorString());
            return QByteArray();
        }
        if (n == 0)
            break;
        h.add(buf.constData(), size_t(n));
    }
    return h.hex();
}

QByteArray sha256File(const QString &path, QString *err, const std::function<void(qint64, qint64)> &progress)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (err)
            *err = QStringLiteral("cannot read %1: %2").arg(path, f.errorString());
        return QByteArray();
    }
    QCryptographicHash h(QCryptographicHash::Sha256);
    QByteArray buf(1 << 20, Qt::Uninitialized);
    const qint64 total = f.size();
    qint64 done = 0;
    for (;;) {
        const qint64 n = f.read(buf.data(), buf.size());
        if (n < 0) {
            if (err)
                *err = QStringLiteral("cannot read %1: %2").arg(path, f.errorString());
            return QByteArray();
        }
        if (n == 0)
            break;
        h.addData(QByteArrayView(buf.constData(), n));
        done += n;
        if (progress)
            progress(done, total);
    }
    return h.result().toHex();
}

} // namespace tb
