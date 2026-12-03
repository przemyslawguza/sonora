#include "VizDelay.h"
#include <algorithm>

namespace {
constexpr qint64 kMaxHoldMs = 8000;         // safety: nothing is held longer than this (+ the delay)
constexpr qint64 kJumpBackMs = 800;         // stream time going back by more than this = a new stream
}

VizDelay::VizDelay(QObject *parent) : QObject(parent)
{
    m_clock.start();
    m_timer.setInterval(8);
    connect(&m_timer, &QTimer::timeout, this, &VizDelay::pump);
}

void VizDelay::setDelayMs(int ms)
{
    m_delay = std::clamp(ms, -500, 4000);
}

bool VizDelay::isDue(const Channel &ch, const Item &it, qint64 now, qint64 pos) const
{
    if (now - it.arrived > kMaxHoldMs + std::max(0, m_delay)) return true;
    if (it.epoch > ch.curEpoch) return false;                // belongs to the next file: wait for the switch
    if (it.streamMs < 0 || pos < 0)                          // no timestamp / no position: plain delay
        return now - it.arrived >= std::max(0, m_delay);
    return it.streamMs <= pos - m_delay;                     // the sound has reached this moment
}

void VizDelay::enqueue(Channel &ch, Item &&it)
{
    it.arrived = m_clock.elapsed();
    if (it.streamMs >= 0) {
        if (ch.lastT >= 0 && it.streamMs + kJumpBackMs < ch.lastT) ++ch.pushEpoch;   // next file started
        ch.lastT = it.streamMs;
    }
    it.epoch = ch.pushEpoch;
    ch.q.push_back(std::move(it));
    if (!m_paused && !m_timer.isActive()) m_timer.start();
}

// The sound has switched to the next file: forget what is left of the old one, show the new one.
void VizDelay::advanceEpoch(Channel &ch)
{
    if (ch.pushEpoch <= ch.curEpoch) return;
    ++ch.curEpoch;
    while (!ch.q.empty() && ch.q.front().epoch < ch.curEpoch) ch.q.pop_front();
}

void VizDelay::streamChanged()
{
    advanceEpoch(m_levels);
    advanceEpoch(m_spectra);
}

void VizDelay::pushLevels(const QVector<double> &peak, const QVector<double> &rms, qint64 streamMs)
{
    if (streamMs < 0 && m_delay <= 0) { emit levels(peak, rms); return; }
    Item it;
    it.streamMs = streamMs;
    it.peak = peak;
    it.rms = rms;
    enqueue(m_levels, std::move(it));
}

void VizDelay::pushSpectrum(const QVector<float> &mag, int rate, qint64 streamMs)
{
    if (streamMs < 0 && m_delay <= 0) { emit spectrum(mag, rate); return; }
    Item it;
    it.streamMs = streamMs;
    it.mag = mag;
    it.rate = rate;
    enqueue(m_spectra, std::move(it));
}

void VizDelay::clear()
{
    m_levels = Channel();
    m_spectra = Channel();
    m_lastPos = -1;
    m_timer.stop();
}

void VizDelay::setPaused(bool paused)
{
    if (m_paused == paused) return;
    m_paused = paused;
    if (paused) m_timer.stop();                              // the sound has stopped: show nothing more
    else if (!m_levels.q.empty() || !m_spectra.q.empty()) m_timer.start();
}

void VizDelay::pump()
{
    if (m_paused) { m_timer.stop(); return; }
    const qint64 now = m_clock.elapsed();
    const qint64 pos = m_pos ? m_pos() : -1;
    if (pos >= 0) {
        if (m_lastPos >= 0 && pos + 1000 < m_lastPos) streamChanged();   // position jumped back: new file is audible
        m_lastPos = pos;
    }
    while (!m_levels.q.empty() && isDue(m_levels, m_levels.q.front(), now, pos)) {
        const Item it = std::move(m_levels.q.front());       // copy out first: a slot may call clear()
        m_levels.q.pop_front();
        emit levels(it.peak, it.rms);
    }
    while (!m_spectra.q.empty() && isDue(m_spectra, m_spectra.q.front(), now, pos)) {
        const Item it = std::move(m_spectra.q.front());
        m_spectra.q.pop_front();
        emit spectrum(it.mag, it.rate);
    }
    if (m_levels.q.empty() && m_spectra.q.empty()) m_timer.stop();
}
