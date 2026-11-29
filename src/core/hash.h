// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QByteArray>
#include <QString>
#include <functional>

namespace tb {

// Streaming XXH3-128 hasher; hex() gives 32 lowercase hex characters.
class Hasher {
public:
    Hasher();
    ~Hasher();
    Hasher(const Hasher &) = delete;
    Hasher &operator=(const Hasher &) = delete;
    void add(const void *data, size_t len);
    QByteArray hex() const;
private:
    void *m_state;
};

// Content hash of a regular file (XXH3-128 hex). Empty on error.
QByteArray hashFile(const QString &path, QString *err = nullptr);
// SHA-256 hex of a file, for archive verification.
QByteArray sha256File(const QString &path, QString *err = nullptr,
                      const std::function<void(qint64, qint64)> &progress = {});

} // namespace tb
