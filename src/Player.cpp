#include "Player.h"
#include <QDebug>
#include <QMutexLocker>
#include <algorithm>
#include <cmath>

namespace {
const bool kDebug = qEnvironmentVariableIsSet("SONORA_DEBUG");     // SONORA_DEBUG=1 sonora
#define DBG(...) do { if (kDebug) qInfo().noquote() << "[sonora/player]" << __VA_ARGS__; } while (0)

QVector<double> readDbArray(const GstStructure *s, const char *name)
{
    QVector<double> out;
    const GValue *val = gst_structure_get_value(s, name);
    if (!val) return out;

    auto push = [&](const GValue *v) {
        const double d = g_value_get_double(v);
        out.append(std::isfinite(d) ? d : -90.0);   // silence is reported as -inf
    };

    if (GST_VALUE_HOLDS_ARRAY(val)) {
        for (guint i = 0; i < gst_value_array_get_size(val); ++i)
            push(gst_value_array_get_value(val, i));
    } else if (G_VALUE_HOLDS_BOXED(val)) {
        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        auto *arr = static_cast<GValueArray *>(g_value_get_boxed(val));
        if (arr)
            for (guint i = 0; i < arr->n_values; ++i)
                push(g_value_array_get_nth(arr, i));
        G_GNUC_END_IGNORE_DEPRECATIONS
    }
    return out;
}

QVector<float> readMagnitudes(const GstStructure *s)
{
    QVector<float> out;
    const GValue *val = gst_structure_get_value(s, "magnitude");
    if (!val || !GST_VALUE_HOLDS_LIST(val)) return out;
    const guint n = gst_value_list_get_size(val);
    out.reserve(int(n));
    for (guint i = 0; i < n; ++i) {
        const GValue *v = gst_value_list_get_value(val, i);
        if (!G_VALUE_HOLDS_FLOAT(v)) return {};
        const float d = g_value_get_float(v);
        out.append(std::isfinite(d) ? d : -90.f);
    }
    return out;
}
}

Player::Player(QObject *parent) : QObject(parent)
{
    // Nothing from GStreamer is touched here: loading playbin + the filter plugins takes a while
    // and is not needed to show the window. The pipeline is created by ensurePipeline().
    connect(&m_poll, &QTimer::timeout, this, &Player::pollBus);
    m_poll.start(20);
}

bool Player::ensurePipeline()
{
    if (m_pipe) return true;
    m_pipe = gst_element_factory_make("playbin", "player");
    if (!m_pipe) return false;
    g_signal_connect(m_pipe, "about-to-finish", G_CALLBACK(&Player::aboutToFinishCb), this);

    GError *err = nullptr;
    // "lv" = sample peak, "tp" = peak of the signal oversampled to 192 kHz (>= 4x for 44.1/48 kHz
    // material, as in ITU-R BS.1770 true-peak metering): it sees overs *between* the samples.
    const QByteArray full = QStringLiteral(
        "tee name=split "
        "split. ! queue ! level name=lv interval=30000000 post-messages=true ! "
        "spectrum name=spec bands=%1 threshold=-90 interval=40000000 "
        "post-messages=true message-magnitude=true "
        "split. ! queue leaky=downstream max-size-buffers=8 max-size-time=0 max-size-bytes=0 ! "
        "audioconvert ! audioresample quality=8 ! audio/x-raw,rate=192000 ! "
        "level name=tp interval=30000000 post-messages=true ! fakesink sync=false async=false")
        .arg(m_specBands).toUtf8();
    GstElement *bin = gst_parse_bin_from_description(full.constData(), TRUE, &err);
    m_haveTp = bin != nullptr;
    if (err) { g_error_free(err); err = nullptr; }
    if (!bin) {   // fall back: no oversampling branch
        const QByteArray simple = QStringLiteral(
            "level name=lv interval=30000000 post-messages=true ! "
            "spectrum name=spec bands=%1 threshold=-90 interval=40000000 "
            "post-messages=true message-magnitude=true").arg(m_specBands).toUtf8();
        bin = gst_parse_bin_from_description(simple.constData(), TRUE, &err);
        if (err) { g_error_free(err); err = nullptr; }
    }
    if (!bin) {   // spectrum plugin missing: meters only
        bin = gst_parse_bin_from_description(
            "level name=lv interval=30000000 post-messages=true", TRUE, &err);
        if (err) g_error_free(err);
    }
    if (bin) {
        m_spec = gst_bin_get_by_name(GST_BIN(bin), "spec");   // may be null
        g_object_set(m_pipe, "audio-filter", bin, nullptr);
    }
    if (GstElement *vsink = gst_element_factory_make("fakesink", nullptr))
        g_object_set(m_pipe, "video-sink", vsink, nullptr);    // audio only

    g_object_set(m_pipe, "volume", m_volume, nullptr);

    installSink(m_outCfg);                                     // chosen sound service / device
    return true;
}

Player::~Player()
{
    if (m_pipe) {
        gst_element_set_state(m_pipe, GST_STATE_NULL);
        if (m_spec) gst_object_unref(m_spec);
        if (m_audioSink) gst_object_unref(m_audioSink);
        gst_object_unref(m_pipe);
    }
}

// The audio sink is always created here (for "automatic": an autoaudiosink) so that we keep a
// handle to it: its position query tells what is being played. The pipeline's own position is
// the MAXIMUM over all sinks, and the unthrottled sink of the true-peak branch is always ~2 s ahead.
void Player::installSink(const AudioOutputConfig &cfg)
{
    QString err;
    GstElement *sink = AudioOutput::createSink(cfg, &err);     // nullptr = automatic
    if (!sink) sink = gst_element_factory_make("autoaudiosink", "audiosink");
    if (sink) gst_object_ref_sink(sink);                       // our reference; playbin takes its own
    g_object_set(m_pipe, "audio-sink", sink, nullptr);
    if (m_audioSink) gst_object_unref(m_audioSink);
    m_audioSink = sink;
    if (!err.isEmpty()) emit outputProblem(err);
}

void Player::setState(State s)
{
    if (m_state == s) return;
    m_state = s;
    emit stateChanged(s);
}

void Player::drainBus()
{
    GstBus *bus = gst_element_get_bus(m_pipe);
    while (GstMessage *m = gst_bus_pop(bus)) gst_message_unref(m);
    gst_object_unref(bus);
}

int Player::sampleRate()
{
    if (m_rate > 0) return m_rate;
    if (m_spec) {
        if (GstPad *pad = gst_element_get_static_pad(m_spec, "sink")) {
            if (GstCaps *caps = gst_pad_get_current_caps(pad)) {
                int r = 0;
                if (gst_caps_get_size(caps) > 0 &&
                    gst_structure_get_int(gst_caps_get_structure(caps, 0), "rate", &r))
                    m_rate = r;
                gst_caps_unref(caps);
            }
            gst_object_unref(pad);
        }
    }
    return m_rate > 0 ? m_rate : 44100;
}

void Player::setTruePeak(bool on)
{
    m_truePeak = on;
}

void Player::setSpectrumBands(int bands)
{
    m_specBands = bands;      // applied in play(), while the pipeline is in NULL state
}

void Player::setOutput(const AudioOutputConfig &cfg)
{
    m_outCfg = cfg;
    if (!m_pipe) return;                // applied when the pipeline is created (first play)
    const State prev = m_state;
    const qint64 pos = prev != Stopped ? position() : 0;       // relative to the track
    cancelPending();
    dropQueued();
    if (m_active) { gst_element_set_state(m_pipe, GST_STATE_NULL); m_active = false; }

    installSink(cfg);
    emit flushed();

    if (prev != Stopped) {                                    // re-open with the new sink, resume where we were
        drainBus();
        m_active = true;
        beginPending(m_segStart + pos, m_gstStop);
        gst_element_set_state(m_pipe, GST_STATE_PLAYING);
    }
}

void Player::play(const QUrl &url, qint64 startMs, qint64 stopMs)
{
    if (!ensurePipeline()) { emit errorMessage(tr("GStreamer 'playbin' element is missing")); return; }
    const QByteArray uri = url.toEncoded();
    const bool segment = startMs >= 0;                        // a track of a CUE-sheet image
    m_rate = 0;
    cancelPending();
    dropQueued();
    emit flushed();
    if (m_spec) g_object_set(m_spec, "bands", guint(m_specBands), nullptr);

    // Gapless: if the predicted next track continues in the same file exactly where this one ends,
    // GStreamer gets no stop position - the file plays on and the track change is only bookkeeping
    // (see checkBoundary). Otherwise the stop position makes the track end exactly where it should.
    qint64 gstStop = stopMs;
    bool sameFile;
    {
        QMutexLocker l(&m_mu);
        sameFile = m_active && uri == m_uri;
        if (segment && stopMs >= 0 && m_gapless && m_next.valid && m_next.uri == uri && m_next.startMs == stopMs)
            gstStop = -1;
    }
    DBG("play" << url.fileName() << "start" << startMs << "stop" << stopMs << "gst-stop" << gstStop
        << "fast-path-possible" << (segment && sameFile));

    // Next track of the same image file: only seek, do not close and re-open the file.
    if (segment && sameFile) {
        m_segStart = startMs;
        m_segStop = stopMs;
        m_gstStop = gstStop;
        m_segMode = true;
        m_armed = false;
        if (seekAbsolute(startMs, gstStop)) {
            gst_element_set_state(m_pipe, GST_STATE_PLAYING);
            setState(Playing);
            return;
        }                                                     // seek refused: re-open the file below
    }

    gst_element_set_state(m_pipe, GST_STATE_NULL);
    m_active = false;
    drainBus();                                               // drop stale messages

    {
        QMutexLocker l(&m_mu);
        m_uri = uri;
    }
    m_segMode = segment;
    m_segStart = segment ? startMs : 0;
    m_segStop = segment ? stopMs : -1;
    m_gstStop = segment ? gstStop : -1;
    m_armed = false;
    g_object_set(m_pipe, "uri", uri.constData(), nullptr);
    // A CUE track from a closed pipeline: start playing muted, seek to the track when data flows
    // (see advancePending) - the beginning of the file is not heard.
    if (segment) beginPending(startMs, gstStop);
    if (gst_element_set_state(m_pipe, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        cancelPending();
        emit errorMessage(tr("Cannot play %1").arg(url.toString()));
        gst_element_set_state(m_pipe, GST_STATE_NULL);
        setState(Stopped);
        return;
    }
    m_active = true;
    setState(Playing);
}

// ------------------------------------------------------------------ gapless playback
void Player::setNext(const QUrl &url, qint64 startMs, qint64 stopMs, quint64 ticket)
{
    QMutexLocker l(&m_mu);
    m_next.url = url;
    m_next.uri = url.toEncoded();
    m_next.startMs = startMs;
    m_next.stopMs = stopMs;
    m_next.ticket = ticket;
    m_next.valid = url.isValid();
}

void Player::clearNext()
{
    QMutexLocker l(&m_mu);
    m_next.valid = false;
}

void Player::setGapless(bool on)
{
    QMutexLocker l(&m_mu);
    m_gapless = on;
    if (!on) m_next.valid = false;
}

void Player::dropQueued()
{
    QMutexLocker l(&m_mu);
    m_awaitStream = false;
    m_queued.valid = false;
}

// playbin emits this about 2 s before the end of the file (in a streaming thread). If the predicted
// next track is another file that starts at its beginning, hand it over now: playbin then plays it
// without a break (verified: no discontinuity in running time, also across sample rates).
void Player::aboutToFinishCb(GstElement *, gpointer self)
{
    static_cast<Player *>(self)->onAboutToFinish();
}

void Player::onAboutToFinish()
{
    Next n;
    {
        QMutexLocker l(&m_mu);
        if (!m_gapless || !m_next.valid || m_awaitStream) return;
        if (m_next.uri == m_uri) return;                      // same file: seek / continuation handle it
        if (m_next.startMs > 50) return;                      // would need a seek into the middle of a file
        n = m_next;
        m_queued = n;
        m_next.valid = false;
        m_awaitStream = true;
    }
    // the mutex is NOT held while calling into GStreamer from this streaming thread
    DBG("about-to-finish: queueing" << n.url.fileName());
    g_object_set(m_pipe, "uri", n.uri.constData(), nullptr);
}

bool Player::takeQueued(Next &out)
{
    QMutexLocker l(&m_mu);
    if (!m_awaitStream) return false;
    out = m_queued;
    m_awaitStream = false;
    return true;
}

// The new file has become audible (STREAM_START reaches the sink at that moment, the sink position
// starts again from 0): from now on the queued track is "the track".
void Player::completeSwitch(const Next &n)
{
    DBG("gapless switch to" << n.url.fileName() << "ticket" << n.ticket);
    {
        QMutexLocker l(&m_mu);
        m_uri = n.uri;
    }
    m_rate = 0;                                               // the new file may have another sample rate
    m_segMode = n.startMs >= 0;
    m_segStart = std::max<qint64>(0, n.startMs);
    m_segStop = n.stopMs;                                     // watched by position, not enforced by GStreamer
    m_gstStop = -1;
    m_armed = false;
    emit advanced(n.ticket);
}

// A CUE track without GStreamer stop position: its end is detected by the position of the sound.
void Player::checkBoundary()
{
    const qint64 raw = rawPosition();
    if (raw < 0) return;
    if (!m_armed) {                                           // ignore stale positions right after a seek
        if (raw < m_segStop) m_armed = true;
        return;
    }
    if (raw < m_segStop) return;

    Next n;
    bool continues = false;
    {
        QMutexLocker l(&m_mu);
        if (m_gapless && m_next.valid && m_next.uri == m_uri && m_next.startMs == m_segStop) {
            n = m_next;
            m_next.valid = false;
            continues = true;
        }
    }
    if (continues) {                                          // next CUE track follows: nothing to do for the sound
        DBG("track boundary at" << m_segStop << "- continuing with ticket" << n.ticket);
        m_segStart = n.startMs;
        m_segStop = n.stopMs;
        emit advanced(n.ticket);
        return;
    }
    DBG("track end at" << m_segStop << "- no continuation prepared");
    gst_element_set_state(m_pipe, GST_STATE_PAUSED);          // the file would play on into the next track
    setState(Stopped);
    emit endOfStream();
}

void Player::beginPending(qint64 startMs, qint64 stopMs)
{
    m_pend = PendWaitFlow;
    m_seekTries = 0;
    m_pendStartMs = startMs;
    m_pendStopMs = stopMs;
    m_pendClock.restart();
    g_object_set(m_pipe, "mute", TRUE, nullptr);              // nothing of the file's beginning is heard
    DBG("start pending: seek to" << startMs << "->" << stopMs << "when data flows");
}

void Player::cancelPending()
{
    if (m_pend == PendNone) return;
    m_pend = PendNone;
    if (m_pipe) g_object_set(m_pipe, "mute", FALSE, nullptr);
}

void Player::advancePending()
{
    const qint64 el = m_pendClock.elapsed();
    GstState cur = GST_STATE_VOID_PENDING, pend = GST_STATE_VOID_PENDING;
    const GstStateChangeReturn r = gst_element_get_state(m_pipe, &cur, &pend, 0);
    if (r == GST_STATE_CHANGE_FAILURE) {                      // the ERROR message on the bus gives the reason
        DBG("pending: state change failed");
        cancelPending();
        return;
    }

    if (m_pend == PendWaitFlow) {
        const qint64 raw = rawPosition();
        // Data flows: the pipeline plays and the sink position advances (or the user paused meanwhile).
        const bool flowing = (r == GST_STATE_CHANGE_SUCCESS && cur == GST_STATE_PLAYING && raw >= 60)
                          || (m_state == Paused && r == GST_STATE_CHANGE_SUCCESS && cur == GST_STATE_PAUSED)
                          || el > 4000;
        if (el > 15000) {
            cancelPending();
            emit errorMessage(tr("Timeout while opening the audio file"));
            stop();
            return;
        }
        if (!flowing) return;
        if (seekAbsolute(m_pendStartMs, m_pendStopMs)) {
            DBG("pending: data flowing after" << el << "ms (state" << cur << "position" << raw << "), seek issued");
            m_pend = PendWaitArrive;
            m_pendClock.restart();
            return;
        }
        if (++m_seekTries < 50) return;                       // refused: retry on the next ticks (~1 s)
        DBG("pending: seek refused" << m_seekTries << "times, giving up");
        cancelPending();
        emit errorMessage(tr("Cannot seek to the start of the track (the player refused the seek)"));
        stop();
        return;
    }

    // PendWaitArrive: the seek was issued; unmute when the track position has been reached
    const qint64 raw = rawPosition();
    const bool arrived = el >= 120 && raw >= m_pendStartMs - 100 && raw < m_pendStartMs + 3000;
    // The seek call already flushed the old audio, so unmuting is harmless even while a slow accurate
    // seek into a big image is still running (position not readable yet): do not wait longer than 0.4 s.
    if (arrived || el > 400) {
        DBG("pending: track position reached" << raw << "after" << el << "ms - unmuting");
        const bool wasPaused = m_state == Paused;
        cancelPending();                                      // unmutes
        if (wasPaused) gst_element_set_state(m_pipe, GST_STATE_PAUSED);
    }
}

void Player::resume()
{
    if (m_pipe && m_state == Paused) {
        gst_element_set_state(m_pipe, GST_STATE_PLAYING);
        setState(Playing);
    }
}

void Player::pause()
{
    if (m_pipe && m_state == Playing) {
        gst_element_set_state(m_pipe, GST_STATE_PAUSED);
        setState(Paused);
    }
}

void Player::stop()
{
    cancelPending();
    dropQueued();
    if (m_pipe) gst_element_set_state(m_pipe, GST_STATE_NULL);
    m_active = false;
    setState(Stopped);
}

// Absolute position in the file. Verified with GStreamer 1.x / playbin:
//  * no SEGMENT flag: the end of the range arrives as a normal EOS, when the sound has really ended
//    (SEGMENT_DONE is posted when the data reaches the sink, up to ~1.2 s before it is played);
//  * the stop is always SET (-1 = until the end of the file): "NONE" would keep the previous track's stop.
bool Player::seekAbsolute(qint64 startMs, qint64 stopMs)
{
    const gboolean ok = gst_element_seek(m_pipe, 1.0, GST_FORMAT_TIME,
                                         GstSeekFlags(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
                                         GST_SEEK_TYPE_SET, gint64(startMs) * GST_MSECOND,
                                         GST_SEEK_TYPE_SET, stopMs >= 0 ? gint64(stopMs) * GST_MSECOND : gint64(-1));
    DBG("seek" << startMs << "->" << stopMs << (ok ? "ok" : "REFUSED"));
    emit flushed();                                            // queued meter/spectrum data is obsolete
    return ok;
}

void Player::seek(qint64 ms)                // relative to the start of the track
{
    if (!m_pipe || m_state == Stopped) return;
    seekAbsolute(m_segStart + std::max<qint64>(0, ms), m_gstStop);
    m_armed = false;
}

void Player::setVolume(double v)
{
    m_volume = v;
    if (m_pipe) g_object_set(m_pipe, "volume", v, nullptr);
}

qint64 Player::rawPosition() const
{
    gint64 pos = 0;
    if (m_audioSink && gst_element_query_position(m_audioSink, GST_FORMAT_TIME, &pos) && pos >= 0)
        return qint64(pos / GST_MSECOND);
    if (m_pipe && gst_element_query_position(m_pipe, GST_FORMAT_TIME, &pos) && pos >= 0)
        return qint64(pos / GST_MSECOND);                       // fallback (sink not answering yet)
    return -1;
}

qint64 Player::position() const
{
    const qint64 raw = rawPosition();
    if (raw < 0) return 0;
    qint64 ms = raw - m_segStart;
    if (ms < 0) ms = 0;
    if (m_segStop >= 0) ms = std::min(ms, m_segStop - m_segStart);
    return ms;
}

qint64 Player::duration() const
{
    if (m_segStop >= 0) return m_segStop - m_segStart;
    gint64 dur = 0;
    if (m_pipe && gst_element_query_duration(m_pipe, GST_FORMAT_TIME, &dur))
        return std::max<qint64>(0, qint64(dur / GST_MSECOND) - m_segStart);
    return 0;
}

void Player::pollBus()
{
    if (!m_pipe) return;

    if (m_pend != PendNone) advancePending();   // starting a CUE track / resuming: polled, see advancePending()

    if (m_pend == PendNone && m_state == Playing && m_segStop >= 0 && m_gstStop < 0)
        checkBoundary();                        // end of a CUE track that continues in the same file

    {   // fallback for the audible switch to a queued file: the sink position jumps back to ~0
        bool awaiting;
        { QMutexLocker l(&m_mu); awaiting = m_awaitStream; }
        if (awaiting) {
            const qint64 raw = rawPosition();
            Next n;
            if (raw >= 0 && m_lastRaw > 0 && raw + 1500 < m_lastRaw && takeQueued(n)) completeSwitch(n);
            m_lastRaw = raw;
        } else {
            m_lastRaw = -1;
        }
    }

    GstBus *bus = gst_element_get_bus(m_pipe);
    while (GstMessage *msg = gst_bus_pop(bus)) {
        switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_ELEMENT: {
            const GstStructure *s = gst_message_get_structure(msg);
            if (!s || m_state == Stopped || m_pend != PendNone) break;   // paused: still queued (VizDelay holds them)
            // stream time of the audio this result describes (middle of its interval)
            guint64 st = 0, du = 0;
            const bool hasT = gst_structure_get_uint64(s, "stream-time", &st);
            gst_structure_get_uint64(s, "duration", &du);
            const qint64 streamMs = hasT ? qint64((st + du / 2) / GST_MSECOND) : -1;
            if (gst_structure_has_name(s, "level")) {
                const QByteArray src = GST_MESSAGE_SRC(msg) ? QByteArray(GST_OBJECT_NAME(GST_MESSAGE_SRC(msg)))
                                                            : QByteArray();
                const bool wantTp = m_truePeak && m_haveTp;
                if ((src == "tp") == wantTp)          // only the selected measurement drives the meter
                    emit levels(readDbArray(s, "peak"), readDbArray(s, "rms"), streamMs);
            } else if (gst_structure_has_name(s, "spectrum")) {
                const QVector<float> mag = readMagnitudes(s);
                if (!mag.isEmpty()) emit spectrum(mag, sampleRate(), streamMs);
            }
            break;
        }
        case GST_MESSAGE_STREAM_START: {                  // a new stream reached the sink: the audible switch
            Next n;
            if (takeQueued(n)) completeSwitch(n);
            break;
        }
        case GST_MESSAGE_EOS:
            DBG("EOS, position" << position() << "segment mode" << m_segMode);
            dropQueued();
            if (!m_segMode) {
                gst_element_set_state(m_pipe, GST_STATE_NULL);
                m_active = false;
            }                                  // CUE track: the file stays open, the next track is a seek away
            setState(Stopped);
            emit endOfStream();
            break;
        case GST_MESSAGE_ERROR: {
            GError *err = nullptr; gchar *dbg = nullptr;
            gst_message_parse_error(msg, &err, &dbg);
            DBG("ERROR" << (err ? err->message : "?") << (dbg ? dbg : ""));
            emit errorMessage(QString::fromUtf8(err ? err->message : "unknown error"));
            if (err) g_error_free(err);
            g_free(dbg);
            dropQueued();
            cancelPending();
            gst_element_set_state(m_pipe, GST_STATE_NULL);
            m_active = false;
            setState(Stopped);
            break;
        }
        default: break;
        }
        gst_message_unref(msg);
    }
    gst_object_unref(bus);
}
