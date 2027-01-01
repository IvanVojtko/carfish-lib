#pragma once

#include <QByteArray>
#include <QtEndian>
#include <QtGlobal>

namespace carfish {

// Volume for interleaved signed 16-bit little-endian PCM, moving to a new
// level over a short ramp instead of jumping (a jump clicks). The session
// lowers the music with it while the navigation voice speaks; an AudioStream
// that encodes its audio itself can do the same in setGain().
class PcmGain
{
public:
    static constexpr int kRampMs = 300; // for the whole way between 0 and 1

    void setTarget(double gain) { m_target = float(qBound(0.0, gain, 1.0)); }
    // From silence up to the target, over the ramp: for a new stream that
    // starts in the middle of the music.
    void fadeIn() { m_gain = 0.0f; }
    double target() const { return double(m_target); }
    // Full volume, and not on the way anywhere: apply() would change nothing.
    bool isUnity() const { return m_gain >= 1.0f && m_target >= 1.0f; }

    void apply(QByteArray &pcm, int sampleRate, int channels)
    {
        if (isUnity() || sampleRate <= 0 || channels <= 0)
            return;
        const float step = 1000.0f / (float(kRampMs) * float(sampleRate));
        const int frames = pcm.size() / (2 * channels);
        uchar *p = reinterpret_cast<uchar *>(pcm.data());
        for (int i = 0; i < frames; ++i) {
            if (m_gain < m_target)
                m_gain = qMin(m_target, m_gain + step);
            else if (m_gain > m_target)
                m_gain = qMax(m_target, m_gain - step);
            for (int c = 0; c < channels; ++c, p += 2)
                qToLittleEndian<qint16>(qint16(qRound(float(qFromLittleEndian<qint16>(p)) * m_gain)), p);
        }
    }

private:
    float m_gain = 1.0f;
    float m_target = 1.0f;
};

} // namespace carfish
