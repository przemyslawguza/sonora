#pragma once
#include <QElapsedTimer>
#include <QObject>
#include <QTimer>
#include <QUrl>
#include <QVector>
#include <gst/gst.h>
#include "AudioOutput.h"

// Thin GStreamer playbin wrapper. A bin "level ! spectrum" is inserted as
// audio-filter; the audio sink ("sound service") is user selectable.
class Player : public QObject
{
    Q_OBJECT
public:
    enum State { Stopped, Playing, Paused };
    Q_ENUM(State)

    explicit Player(QObject *parent = nullptr);
    ~Player() override;

    State state() const { return m_state; }
    qint64 position() const;   // ms, relative to the track
    qint64 rawPosition() const;// ms in the file, taken from the AUDIO SINK (= what is being played); -1 if unknown
    qint64 duration() const;   // ms

public slots:
    // startMs >= 0: play only a part of the file (a CUE-sheet track): from startMs to stopMs
    // (stopMs < 0 = until the end of the file). position()/duration()/seek() are then relative
    // to the track, not to the file.
    void play(const QUrl &url, qint64 startMs = -1, qint64 stopMs = -1);
    void resume();
    void pause();
    void stop();
    void seek(qint64 ms);
    void setVolume(double linear);          // 0.0 .. 1.0
    void setOutput(const AudioOutputConfig &cfg);   // switches sink, keeps position when playing
    void setSpectrumBands(int bands);       // FFT resolution, applied from the next track
    void setTruePeak(bool on);              // meter shows inter-sample (true) peaks

signals:
    // streamMs: stream time of the audio the result describes (-1 = unknown). The results arrive
    // long before that audio is played; see VizDelay.
    void levels(const QVector<double> &peakDb, const QVector<double> &rmsDb, qint64 streamMs);
    void spectrum(const QVector<float> &magnitudeDb, int sampleRate, qint64 streamMs);
    void flushed();                         // seek / new track / output change: queued visual data is obsolete
    void stateChanged(Player::State s);
    void endOfStream();
    void errorMessage(const QString &msg);      // playback problem
    void outputProblem(const QString &msg);     // output selection problem (not a track error)

private slots:
    void pollBus();

private:
    void setState(State s);
    int sampleRate();
    void drainBus();
    bool seekAbsolute(qint64 startMs, qint64 stopMs);
    void beginPending(qint64 startMs, qint64 stopMs);
    void advancePending();
    void cancelPending();
    void installSink(const AudioOutputConfig &cfg);
    bool ensurePipeline();                  // plugins are loaded only when first needed

    GstElement *m_pipe = nullptr;
    GstElement *m_spec = nullptr;
    GstElement *m_audioSink = nullptr;      // our own reference: its position is the playback position
    int m_rate = 0;
    int m_specBands = 2048;
    bool m_truePeak = true;
    double m_volume = 0.5;
    AudioOutputConfig m_outCfg;             // applied when the pipeline is created
    bool m_haveTp = false;                  // oversampled "tp" level element exists
    // CUE-sheet segment: the pipeline plays one file, only [m_segStart, m_segStop) is "the track"
    qint64 m_segStart = 0, m_segStop = -1;
    bool m_segMode = false;                 // the open file is played as CUE tracks (kept open at EOS)
    bool m_active = false;                  // pipeline is open (PAUSED/PLAYING) with m_uri
    // Starting a CUE track (or resuming after an output change) from a closed pipeline: the file is
    // started muted and played from its beginning until data really flows - exactly the situation of a
    // file that is already playing, which accepts the seek - then the seek to the track is issued
    // (retried if refused) and the sound is unmuted once the track position has been reached.
    // Everything is polled (pollBus), nothing depends on a particular bus message.
    enum PendPhase { PendNone, PendWaitFlow, PendWaitArrive };
    PendPhase m_pend = PendNone;
    int m_seekTries = 0;
    qint64 m_pendStartMs = 0, m_pendStopMs = -1;
    QElapsedTimer m_pendClock;
    QByteArray m_uri;
    State m_state = Stopped;
    QTimer m_poll;
};
