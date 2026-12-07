#include "mixer/basetrackplayer.h"

#include <QMessageBox>
#include <QMetaMethod>
#include <memory>

#include "control/controlencoder.h"
#include "control/controlobject.h"
#include "engine/channels/enginedeck.h"
#include "engine/controls/enginecontrol.h"
#include "engine/defs_keylock.h"
#include "engine/engine.h"
#include "engine/enginebuffer.h"
#include "engine/enginemixer.h"
#include "engine/sync/enginesync.h"
#include "mixer/playerinfo.h"
#include "mixer/playermanager.h"
#include "moc_basetrackplayer.cpp"
#include "track/cue.h"
#include "track/track.h"
#include "util/sandbox.h"
#include "vinylcontrol/defs_vinylcontrol.h"
#include "waveform/renderers/waveformwidgetrenderer.h"

namespace {

constexpr double kNoTrackColor = -1;
const QString kEffectGroupFormat = QStringLiteral("[EqualizerRack1_%1_Effect1]");

inline double trackColorToDouble(mixxx::RgbColor::optional_t color) {
    return (color ? static_cast<double>(*color) : kNoTrackColor);
}
} // namespace

BaseTrackPlayer::BaseTrackPlayer(PlayerManager* pParent, const QString& group)
        : BasePlayer(pParent, group) {
}

BaseTrackPlayerImpl::BaseTrackPlayerImpl(
        PlayerManager* pParent,
        UserSettingsPointer pConfig,
        EngineMixer* pMixingEngine,
        EffectsManager* pEffectsManager,
        EngineChannel::ChannelOrientation defaultOrientation,
        const ChannelHandleAndGroup& handleGroup,
        bool defaultMainMix,
        bool defaultHeadphones,
        bool primaryDeck)
        : BaseTrackPlayer(pParent, handleGroup.name()),
          m_pConfig(pConfig),
          m_pEngineMixer(pMixingEngine),
          m_pLoadedTrack(),
          m_pPrevFailedTrackId(),
          m_replaygainPending(false),
          m_pChannelToCloneFrom(nullptr),
          m_loopInPoint(ControlFlag::AllowMissingOrInvalid),
          m_loopOutPoint(ControlFlag::AllowMissingOrInvalid),
          m_key(ControlFlag::AllowMissingOrInvalid),
          m_focusedHotcueIndexCO(ControlFlag::AllowMissingOrInvalid),
          m_quantizeEnabled(ControlFlag::AllowMissingOrInvalid),
          m_replayGain(ControlFlag::AllowMissingOrInvalid),
          m_lowFilter(ControlFlag::AllowMissingOrInvalid),
          m_midFilter(ControlFlag::AllowMissingOrInvalid),
          m_highFilter(ControlFlag::AllowMissingOrInvalid),
          m_lowFilterKill(ControlFlag::AllowMissingOrInvalid),
          m_midFilterKill(ControlFlag::AllowMissingOrInvalid),
          m_highFilterKill(ControlFlag::AllowMissingOrInvalid),
          m_preGain(ControlFlag::AllowMissingOrInvalid),
          m_rateRatio(ControlFlag::AllowMissingOrInvalid),
          m_pitch(ControlFlag::AllowMissingOrInvalid),
          m_pitchAdjust(ControlFlag::AllowMissingOrInvalid),
          m_keylock(ControlFlag::AllowMissingOrInvalid),
          m_keylockMode(ControlFlag::AllowMissingOrInvalid) {
    auto channel = std::make_unique<EngineDeck>(handleGroup,
            pConfig,
            pMixingEngine,
            pEffectsManager,
            defaultOrientation,
            primaryDeck);
    m_pChannel = channel.get();

    EngineBuffer* pEngineBuffer = m_pChannel->getEngineBuffer();
    pMixingEngine->addChannel(std::move(channel));

    // Set the routing option defaults for the main and headphone mixes.
    m_pChannel->setMainMix(defaultMainMix);
    m_pChannel->setPfl(defaultHeadphones);

    // Connect our signals and slots with the EngineBuffer's signals and
    // slots. This will let us know when the reader is done loading a track, and
    // let us request that the reader load a track.
    connect(pEngineBuffer, &EngineBuffer::trackLoaded, this, &BaseTrackPlayerImpl::slotTrackLoaded);
    connect(pEngineBuffer,
            &EngineBuffer::trackLoadFailed,
            this,
            &BaseTrackPlayerImpl::slotLoadFailed);
    connect(pEngineBuffer,
            &EngineBuffer::noVinylControlInputConfigured,
            this,
            // signal-to-signal
            &BaseTrackPlayerImpl::noVinylControlInputConfigured);

    // Update some PollingControlProxy where CO are only available after EngineBuffer
    // which creates various EngineControls
    m_focusedHotcueIndexCO = PollingControlProxy(getGroup(), "hotcue_focus");
    m_quantizeEnabled = PollingControlProxy(getGroup(), QStringLiteral("quantize"));
    m_loopInPoint = PollingControlProxy(getGroup(), QStringLiteral("loop_start_position"));
    m_loopOutPoint = PollingControlProxy(getGroup(), QStringLiteral("loop_end_position"));
    m_preGain = PollingControlProxy(getGroup(), "pregain");
    m_key = PollingControlProxy(getGroup(), "file_key");
    m_replayGain = PollingControlProxy(getGroup(), "replaygain");
    m_rateRatio = PollingControlProxy(getGroup(), "rate_ratio");
    m_pitch = PollingControlProxy(getGroup(), "pitch");
    m_pitchAdjust = PollingControlProxy(getGroup(), "pitch_adjust");
    m_keylock = PollingControlProxy(getGroup(), "keylock");
    m_keylockMode = PollingControlProxy(getGroup(), "keylockMode");

    m_pEject = std::make_unique<ControlPushButton>(ConfigKey(getGroup(), "eject"));
    connect(m_pEject.get(),
            &ControlObject::valueChanged,
            this,
            &BaseTrackPlayerImpl::slotEjectTrack);

    // Duration of the current song, we create this one because nothing else does.
    m_pDuration = std::make_unique<ControlObject>(
        ConfigKey(getGroup(), "duration"));

    // Track color of the current track
    m_pTrackColor = std::make_unique<ControlObject>(
            ConfigKey(getGroup(), "track_color"));
    m_pTrackColor->set(kNoTrackColor);
    m_pTrackColor->connectValueChangeRequest(
            this, &BaseTrackPlayerImpl::slotTrackColorChangeRequest);

    m_pTrackColorPrev = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "track_color_prev"));
    connect(m_pTrackColorPrev.get(),
            &ControlPushButton::valueChanged,
            this,
            [this](double value) {
                if (value > 0) {
                    BaseTrackPlayerImpl::slotTrackColorSelector(-1);
                }
            });

    m_pTrackColorNext = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "track_color_next"));
    connect(m_pTrackColorNext.get(),
            &ControlPushButton::valueChanged,
            this,
            [this](double value) {
                if (value > 0) {
                    BaseTrackPlayerImpl::slotTrackColorSelector(1);
                }
            });

    m_pTrackColorSelect = std::make_unique<ControlEncoder>(
            ConfigKey(getGroup(), "track_color_selector"), false);
    connect(m_pTrackColorSelect.get(),
            &ControlEncoder::valueChanged,
            this,
            [this](double steps) {
                int iSteps = static_cast<int>(steps);
                BaseTrackPlayerImpl::slotTrackColorSelector(iSteps);
            });

    m_pStarsUp = std::make_unique<ControlPushButton>(ConfigKey(getGroup(), "stars_up"));
    connect(m_pStarsUp.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                if (value > 0) {
                    slotTrackRatingChangeRequestRelative(1);
                }
            });
    m_pStarsDown = std::make_unique<ControlPushButton>(ConfigKey(getGroup(), "stars_down"));
    connect(m_pStarsDown.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                if (value > 0) {
                    slotTrackRatingChangeRequestRelative(-1);
                }
            });

    m_pStarsOne = std::make_unique<ControlPushButton>(ConfigKey(getGroup(), "stars_one"));
    connect(m_pStarsOne.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                if (value > 0) {
                    slotTrackRatingChangeRequest(1);
                }
            });

    m_pStarsTwo = std::make_unique<ControlPushButton>(ConfigKey(getGroup(), "stars_two"));
    connect(m_pStarsTwo.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                if (value > 0) {
                    slotTrackRatingChangeRequest(2);
                }
            });

    m_pStarsThree = std::make_unique<ControlPushButton>(ConfigKey(getGroup(), "stars_three"));
    connect(m_pStarsThree.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                if (value > 0) {
                    slotTrackRatingChangeRequest(3);
                }
            });

    m_pStarsFour = std::make_unique<ControlPushButton>(ConfigKey(getGroup(), "stars_four"));
    connect(m_pStarsFour.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                if (value > 0) {
                    slotTrackRatingChangeRequest(4);
                }
            });

    m_pStarsFive = std::make_unique<ControlPushButton>(ConfigKey(getGroup(), "stars_five"));
    connect(m_pStarsFive.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                if (value > 0) {
                    slotTrackRatingChangeRequest(5);
                }
            });

    // Deck cloning
    m_pCloneFromDeck = std::make_unique<ControlObject>(
            ConfigKey(getGroup(), "CloneFromDeck"),
            false);
    connect(m_pCloneFromDeck.get(),
            &ControlObject::valueChanged,
            this,
            &BaseTrackPlayerImpl::slotCloneFromDeck);

    // Sampler cloning
    m_pCloneFromSampler = std::make_unique<ControlObject>(
            ConfigKey(getGroup(), "CloneFromSampler"),
            false);
    connect(m_pCloneFromSampler.get(),
            &ControlObject::valueChanged,
            this,
            &BaseTrackPlayerImpl::slotCloneFromSampler);

    // Load track from other deck/sampler
    m_pLoadTrackFromDeck = std::make_unique<ControlObject>(
            ConfigKey(getGroup(), "LoadTrackFromDeck"),
            false);
    connect(m_pLoadTrackFromDeck.get(),
            &ControlObject::valueChanged,
            this,
            &BaseTrackPlayerImpl::slotLoadTrackFromDeck);
    m_pLoadTrackFromSampler = std::make_unique<ControlObject>(
            ConfigKey(getGroup(), "LoadTrackFromSampler"),
            false);
    connect(m_pLoadTrackFromSampler.get(),
            &ControlObject::valueChanged,
            this,
            &BaseTrackPlayerImpl::slotLoadTrackFromSampler);
    m_pLoadTrackFromPreviewDeck = std::make_unique<ControlObject>(
            ConfigKey(getGroup(), "LoadTrackFromPreviewDeck"),
            false);
    connect(m_pLoadTrackFromPreviewDeck.get(),
            &ControlObject::valueChanged,
            this,
            &BaseTrackPlayerImpl::slotLoadTrackFromPreviewDeck);

    // Waveform controls
    // This acts somewhat like a ControlPotmeter, but the normal _up/_down methods
    // do not work properly with this CO.
    m_pWaveformZoom =
            std::make_unique<ControlObject>(ConfigKey(getGroup(), "waveform_zoom"));
    m_pWaveformZoom->connectValueChangeRequest(this,
            &BaseTrackPlayerImpl::slotWaveformZoomValueChangeRequest,
            Qt::DirectConnection);
    m_pWaveformZoom->set(1.0);
    m_pWaveformZoomUp = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "waveform_zoom_up"));
    connect(m_pWaveformZoomUp.get(),
            &ControlPushButton::valueChanged,
            this,
            &BaseTrackPlayerImpl::slotWaveformZoomUp);
    m_pWaveformZoomDown = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "waveform_zoom_down"));
    connect(m_pWaveformZoomDown.get(),
            &ControlPushButton::valueChanged,
            this,
            &BaseTrackPlayerImpl::slotWaveformZoomDown);
    m_pWaveformZoomSetDefault = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "waveform_zoom_set_default"));
    connect(m_pWaveformZoomSetDefault.get(),
            &ControlPushButton::valueChanged,
            this,
            &BaseTrackPlayerImpl::slotWaveformZoomSetDefault);

    m_pShiftCuesEarlier = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "shift_cues_earlier"));
    connect(m_pShiftCuesEarlier.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                slotShiftCuesMillisButton(value, -Cue::kShiftCuesOffsetMillis);
            });
    m_pShiftCuesLater = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "shift_cues_later"));
    connect(m_pShiftCuesLater.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                slotShiftCuesMillisButton(value, Cue::kShiftCuesOffsetMillis);
            });
    m_pShiftCuesEarlierSmall = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "shift_cues_earlier_small"));
    connect(m_pShiftCuesEarlierSmall.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                slotShiftCuesMillisButton(value, -Cue::kShiftCuesOffsetMillisSmall);
            });
    m_pShiftCuesLaterSmall = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "shift_cues_later_small"));
    connect(m_pShiftCuesLaterSmall.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                slotShiftCuesMillisButton(value, -Cue::kShiftCuesOffsetMillisSmall);
            });
    m_pShiftCues = std::make_unique<ControlObject>(
            ConfigKey(getGroup(), "shift_cues"));
    connect(m_pShiftCues.get(),
            &ControlObject::valueChanged,
            this,
            &BaseTrackPlayerImpl::slotShiftCuesMillis);
    // the same for the currently focused (last touched) hotcue, if there is one
    m_pShiftFocusedHotcueEarlier = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "shift_focused_hotcue_earlier"));
    connect(m_pShiftFocusedHotcueEarlier.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                slotShiftFocusedHotcueMillisButton(
                        value, -Cue::kShiftCuesOffsetMillis);
            });
    m_pShiftFocusedHotcueLater = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "shift_focused_hotcue_later"));
    connect(m_pShiftFocusedHotcueLater.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                slotShiftFocusedHotcueMillisButton(
                        value, Cue::kShiftCuesOffsetMillis);
            });
    m_pShiftFocusedHotcueEarlierSmall = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "shift_focused_hotcue_earlier_small"));
    connect(m_pShiftFocusedHotcueEarlierSmall.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                slotShiftFocusedHotcueMillisButton(value, -Cue::kShiftCuesOffsetMillisSmall);
            });
    m_pShiftFocusedHotcueLaterSmall = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "shift_focused_hotcue_later_small"));
    connect(m_pShiftFocusedHotcueLaterSmall.get(),
            &ControlObject::valueChanged,
            this,
            [this](double value) {
                slotShiftFocusedHotcueMillisButton(value, Cue::kShiftCuesOffsetMillisSmall);
            });
    m_pShiftFocusedHotcue = std::make_unique<ControlObject>(
            ConfigKey(getGroup(), "shift_focused_hotcue"));
    connect(m_pShiftFocusedHotcue.get(),
            &ControlObject::valueChanged,
            this,
            &BaseTrackPlayerImpl::slotShiftFocusedHotcueMillis);

    // BPM and key of the current song
    m_pFileBPM = std::make_unique<ControlObject>(ConfigKey(getGroup(), "file_bpm"));
    m_pVisualBpm = std::make_unique<ControlObject>(ConfigKey(getGroup(), "visual_bpm"));
    m_pVisualKey = std::make_unique<ControlObject>(ConfigKey(getGroup(), "visual_key"));

    m_pTimeElapsed = std::make_unique<ControlObject>(ConfigKey(getGroup(), "time_elapsed"));
    m_pTimeRemaining = std::make_unique<ControlObject>(ConfigKey(getGroup(), "time_remaining"));
    m_pEndOfTrack = std::make_unique<ControlObject>(ConfigKey(getGroup(), "end_of_track"));

    m_pPlay = make_parented<ControlProxy>(getGroup(), "play", this);
    m_pPlay->connectValueChanged(this, &BaseTrackPlayerImpl::slotPlayToggled);

    m_pUpdateReplayGainFromPregain = std::make_unique<ControlPushButton>(
            ConfigKey(getGroup(), "update_replaygain_from_pregain"));
    m_pUpdateReplayGainFromPregain->connectValueChangeRequest(this,
            &BaseTrackPlayerImpl::slotUpdateReplayGainFromPregain);

    m_ejectTimer.start();

    if (!primaryDeck) {
        return;
    }

#ifdef __STEM__
    m_pStemColors.reserve(mixxx::kMaxSupportedStems);
    QString group = getGroup();
    for (int stemIdx = 0; stemIdx < mixxx::kMaxSupportedStems; stemIdx++) {
        QString stemGroup = EngineDeck::getGroupForStem(group, stemIdx);
        m_pStemColors.emplace_back(std::make_unique<ControlObject>(
                ConfigKey(stemGroup, QStringLiteral("color"))));
        m_pStemColors.back()->set(kNoTrackColor);
        m_pStemColors.back()->setReadOnly();
    }
#endif
}

BaseTrackPlayerImpl::~BaseTrackPlayerImpl() {
    unloadTrack();
}

TrackPointer BaseTrackPlayerImpl::loadFakeTrack(bool bPlay, double filebpm) {
    TrackPointer pTrack = Track::newTemporary();
    pTrack->setAudioProperties(
            mixxx::kEngineChannelOutputCount,
            mixxx::audio::SampleRate(44100),
            mixxx::audio::Bitrate(),
            mixxx::Duration::fromSeconds(10));
    if (filebpm > 0) {
        pTrack->trySetBpm(filebpm);
    }

    TrackPointer pOldTrack = m_pLoadedTrack;
    m_pLoadedTrack = pTrack;
    if (m_pLoadedTrack) {
        // Listen for updates to the file's BPM
        connectLoadedTrack();
    }

    // Request a new track from EngineBuffer
    EngineBuffer* pEngineBuffer = m_pChannel->getEngineBuffer();
    pEngineBuffer->loadFakeTrack(pTrack, bPlay);

    // await slotTrackLoaded()/slotLoadFailed()
    emit loadingTrack(pTrack, pOldTrack);

    return pTrack;
}

void BaseTrackPlayerImpl::loadTrack(TrackPointer pTrack) {
    DEBUG_ASSERT(!m_pLoadedTrack);

    m_pLoadedTrack = std::move(pTrack);
    if (!m_pLoadedTrack) {
        // nothing to
        return;
    }

    // Note: the track's saved loop is restored by
    // LoopingControl::trackLoaded() only after the track has been handed
    // over to the engine, so it can never be applied to the loop cue of the
    // previously loaded track.

    if (m_pChannelToCloneFrom) {
#ifdef __STEM__
        auto* pDeckToClone = qobject_cast<EngineDeck*>(m_pChannelToCloneFrom);
        if (pDeckToClone && m_pLoadedTrack && m_pLoadedTrack->hasStem() && m_pChannel) {
            m_pChannel->cloneStemState(pDeckToClone);
        }
#endif
    }

    connectLoadedTrack();
}

void BaseTrackPlayerImpl::slotEjectTrack(double v) {
    if (v <= 0) {
        return;
    }

    // Don't allow eject while playing a track. We don't need to lock to
    // call ControlObject::get() so this is fine.
    if (m_pPlay->toBool()) {
        return;
    }

    if (m_pPlayerManager) {
        mixxx::Duration elapsed = m_ejectTimer.restart();

        // Double-click always restores the last replaced track, i.e. un-eject the second
        // last track: the first click ejects or unejects, and the second click reloads.
        if (elapsed < mixxx::Duration::fromMillis(kUnreplaceDelay)) {
            TrackPointer lastEjected = m_pPlayerManager->getSecondLastEjectedTrack();
            if (lastEjected) {
                slotLoadTrack(lastEjected,
#ifdef __STEM__
                        mixxx::StemChannelSelection(),
#endif
                        false);
            }
            return;
        }

        // With no loaded track a single click reloads the last ejected track.
        if (!m_pLoadedTrack) {
            TrackPointer lastEjected = m_pPlayerManager->getLastEjectedTrack();
            if (lastEjected) {
                slotLoadTrack(lastEjected,
#ifdef __STEM__
                        mixxx::StemChannelSelection(),
#endif
                        false);
            }
            return;
        }
    }

    m_pChannel->getEngineBuffer()->ejectTrack();
}

TrackPointer BaseTrackPlayerImpl::unloadTrack() {
    if (!m_pLoadedTrack) {
        // nothing to do
        return TrackPointer();
    }
    PlayerInfo::instance().setTrackInfo(getGroup(), TrackPointer());

    disconnectLoadedTrack();

    // Remove the temp loop cue if the option is set
    // TODO add option to DlgPrefDecks
    if (true) {
        m_pLoadedTrack->removeTempLoopCue();
    }

    // Do not reset m_pReplayGain here, because the track might be still
    // playing and the last buffer will be processed.

    if (m_pPlay->toBool()) {
        m_pPlay->set(0.0);
    }

#ifdef __STEM__
    if (m_pStemColors.size()) {
        for (const auto& stemColorCo : m_pStemColors) {
            stemColorCo->forceSet(kNoTrackColor);
        }
    }
#endif

    TrackPointer pUnloadedTrack(std::move(m_pLoadedTrack));
    DEBUG_ASSERT(!m_pLoadedTrack);
    emit trackUnloaded(pUnloadedTrack);
    return pUnloadedTrack;
}

void BaseTrackPlayerImpl::connectLoadedTrack() {
    connect(m_pLoadedTrack.get(),
            &Track::bpmChanged,
            this,
            [this] {
                TrackPointer pTrack = m_pLoadedTrack;
                if (pTrack) {
                    m_pFileBPM->set(pTrack->getBpm());
                }
            });

    connect(m_pLoadedTrack.get(),
            &Track::keyChanged,
            this,
            [this] {
                TrackPointer pTrack = m_pLoadedTrack;
                if (pTrack) {
                    const auto key = pTrack->getKeys().getGlobalKey();
                    m_key.set(static_cast<double>(key));
                }
            });

    // Listen for updates to the file's Replay Gain
    connect(m_pLoadedTrack.get(),
            &Track::replayGainUpdated,
            this,
            &BaseTrackPlayerImpl::slotSetReplayGain);
    connect(m_pLoadedTrack.get(),
            &Track::replayGainAdjusted,
            this,
            &BaseTrackPlayerImpl::slotAdjustReplayGain);

    connect(m_pLoadedTrack.get(),
            &Track::colorUpdated,
            this,
            &BaseTrackPlayerImpl::slotSetTrackColor);

    // Forward the update signal, i.e. use BaseTrackPlayer as relay.
    // Currently only used by WStarRating which is connected in
    // LegacySkinParser::parseStarRating
    connect(m_pLoadedTrack.get(),
            &Track::ratingUpdated,
            this,
            &BaseTrackPlayerImpl::trackRatingChanged);
}

void BaseTrackPlayerImpl::disconnectLoadedTrack() {
    // WARNING: Never. Ever. call bare disconnect() on an object. Mixxx
    // relies on signals and slots to get tons of things done. Don't
    // randomly disconnect things.
    disconnect(m_pLoadedTrack.get(), nullptr, this, nullptr);
}

#ifdef __STEM__
void BaseTrackPlayerImpl::slotLoadTrack(TrackPointer pNewTrack,
        mixxx::StemChannelSelection stemMask,
        bool bPlay) {
#else
void BaseTrackPlayerImpl::slotLoadTrack(TrackPointer pNewTrack,
        bool bPlay) {
#endif
    //qDebug() << "BaseTrackPlayerImpl::slotLoadTrack" << getGroup() << pNewTrack.get();
    // Before loading the track, ensure we have access. This uses lazy
    // evaluation to make sure track isn't NULL before we dereference it.
    if (pNewTrack) {
        auto fileInfo = pNewTrack->getFileInfo();
        if (!Sandbox::askForAccess(&fileInfo)) {
            // We don't have access.
            return;
        }
    }

    auto pOldTrack = unloadTrack();

    loadTrack(pNewTrack);

    // await slotTrackLoaded()/slotLoadFailed()
    // emit this before pEngineBuffer->loadTrack() to avoid receiving
    // unexpected slotTrackLoaded() before, in case the track is still cached #10504.
    emit loadingTrack(pNewTrack, pOldTrack);

    // Request a new track from EngineBuffer
    EngineBuffer* pEngineBuffer = m_pChannel->getEngineBuffer();
#ifdef __STEM__
    pEngineBuffer->loadTrack(pNewTrack,
            stemMask,
            bPlay,
            m_pChannelToCloneFrom);

    // Select a specific stem if requested
    emit selectedStems(stemMask);
#else
    pEngineBuffer->loadTrack(pNewTrack, bPlay, m_pChannelToCloneFrom);
#endif
}

void BaseTrackPlayerImpl::slotLoadFailed(TrackPointer pTrack, const QString& reason) {
    // Note: This slot can be a load failure from the current track or a
    // a delayed signal from a previous load.
    // We have probably received a slotTrackLoaded signal, of an old track that
    // was loaded before. Here we must unload the
    // We must unload the track m_pLoadedTrack as well
    if (pTrack == m_pLoadedTrack) {
        qDebug() << "Failed to load track" << pTrack->getFileInfo() << reason;
        slotTrackLoaded(TrackPointer(), pTrack);
    } else if (pTrack) {
        qDebug() << "Stray failed to load track" << pTrack->getFileInfo() << reason;
    } else {
        qDebug() << "Failed to load track (NULL track object)" << reason;
    }
    m_pChannelToCloneFrom = nullptr;

    // Alert user.
    // The QMessageBox blocks the event loop (and the GUI since it's modal dialog),
    // though if a controller's Load button was pressed repeatedly we may get
    // multiple identical messages for the same track.
    // Avoid this and show only one message per track track at a time.
    if (pTrack && m_pPrevFailedTrackId == pTrack->getId()) {
        return;
    } else if (pTrack) {
        m_pPrevFailedTrackId = pTrack->getId();
    }
    QMessageBox::warning(nullptr, tr("Couldn't load track."), reason);
    m_pPrevFailedTrackId = TrackId();
}

void BaseTrackPlayerImpl::slotTrackLoaded(TrackPointer pNewTrack,
                                          TrackPointer pOldTrack) {
    //qDebug() << "BaseTrackPlayerImpl::slotTrackLoaded" << pNewTrack.get() << pOldTrack.get();
    if (!pNewTrack &&
            pOldTrack &&
            pOldTrack == m_pLoadedTrack) {
        // eject Track
        unloadTrack();

        // Causes the track's data to be saved back to the library database and
        // for all the widgets to change the track and update themselves.
        emit loadingTrack(pNewTrack, pOldTrack);
        m_pDuration->set(0);
        m_pFileBPM->set(0);
        m_key.set(0);
        slotSetTrackColor(std::nullopt);
        m_loopInPoint.set(kNoTrigger);
        m_loopOutPoint.set(kNoTrigger);
        m_pLoadedTrack.reset();
        emit playerEmpty();
        emit trackRatingChanged(0);
    } else if (pNewTrack && pNewTrack == m_pLoadedTrack) {
        // NOTE(uklotzde): In a previous version track metadata was reloaded
        // from the source file at this point again. This is no longer necessary
        // since track objects will always be created in a controlled manner
        // and populated from the database and their source file as required
        // before handing them out to application code.
        // TODO(XXX): Don't hesitate to delete the preceding NOTE if you think
        // that it is not needed anymore.

        // Update the BPM and duration values that are stored in ControlObjects
        m_pDuration->set(m_pLoadedTrack->getDuration());
        m_pFileBPM->set(m_pLoadedTrack->getBpm());
        m_key.set(m_pLoadedTrack->getKey());
        slotSetTrackColor(m_pLoadedTrack->getColor());

        if (m_pConfig->getValue(
                    ConfigKey("[Mixer Profile]", "EqAutoReset"), false) &&
                m_lowFilter.valid() && m_lowFilterKill.valid() &&
                m_midFilter.valid() && m_midFilterKill.valid() &&
                m_highFilter.valid() && m_highFilterKill.valid()) {
            m_lowFilter.set(1.0);
            m_midFilter.set(1.0);
            m_highFilter.set(1.0);
            m_lowFilterKill.set(0.0);
            m_midFilterKill.set(0.0);
            m_highFilterKill.set(0.0);
        }
        if (m_pConfig->getValue(
                ConfigKey("[Mixer Profile]", "GainAutoReset"), false)) {
            m_preGain.set(1.0);
        }

        if (!m_pChannelToCloneFrom) {
            TrackLoadReset reset = m_pConfig->getValue(
                    ConfigKey("[Controls]", "SpeedAutoReset"), TrackLoadReset::RESET_PITCH);
            if (reset == TrackLoadReset::RESET_SPEED ||
                    reset == TrackLoadReset::RESET_ULTRASPEED ||
                    reset == TrackLoadReset::RESET_PITCH_AND_SPEED ||
                    reset == TrackLoadReset::RESET_PITCH_AND_ULTRASPEED) {
                qWarning() << "BaseTrackPLayer::slotTrackLoaded -- SPEED || "
                              "ULTRASPEED || PITCH_SPEED || PITCH_ULTRASPEED";
                // Avoid resetting speed if sync lock is enabled and other decks with sync enabled
                // are playing, as this would change the speed of already playing decks.
                if (!m_pEngineMixer->getEngineSync()->otherSyncedPlaying(getGroup())) {
                    qWarning() << "--> !otherSyncedPlaying" << getGroup();
                    if (reset == TrackLoadReset::RESET_SPEED ||
                            reset == TrackLoadReset::RESET_PITCH_AND_SPEED) {
                        qWarning() << "--> SPEED || PITCH_SPEED --> reset rate_ratio 1.0";
                        m_rateRatio.set(1.0);
                    }

                    // TODO this seems to interfere with Sync:
                    // * Sync enabled on both decks, bot stopped
                    // * rate_ultra significantly off on deck1
                    // * load track to deck1
                    //   = rate visuals are reset, actual rate is not
                    //    ( disable Sync on deck2, load the same track
                    //    ( = waveforms/beats don't match
                    auto* pRateUltraControl = ControlObject::getControl(m_group, "rate_ultra");
                    if (pRateUltraControl) {
                        // && reset == TrackLoadReset::RESET_PITCH_AND_ULTRASPEED ??
                        // Always reset rate_ultra - in case it has been touched
                        qWarning() << "--> reset ultra 0.0";
                        pRateUltraControl->set(0);
                    }
                } else {
                    qWarning() << "--> has otherSyncedPlaying (" << getGroup()
                               << ") -> don't reset rate_ratio/rate_ultra";
                    // if (reset == TrackLoadReset::RESET_ULTRASPEED || reset ==
                    // TrackLoadReset::RESET_PITCH_AND_ULTRASPEED) {
                    //     auto* pRateUltraControl =
                    //     ControlObject::getControl(m_group, "rate_ultra"); if
                    //     (pRateUltraControl) {
                    //         // && reset ==
                    //         TrackLoadReset::RESET_PITCH_AND_ULTRASPEED ??
                    //         // Always reset rate_ultra - in case it has been
                    //         touched qWarning() << "--> reset ultra 0.0";
                    //         pRateUltraControl->set(0);
                    //     }
                    // }
                }
            }
            if (reset == TrackLoadReset::RESET_PITCH ||
                    reset == TrackLoadReset::RESET_PITCH_AND_SPEED ||
                    reset == TrackLoadReset::RESET_PITCH_AND_ULTRASPEED) {
                // With KeylockMode::LockCurrentKey we need to reset `pitch`
                // instead of `pitch_adjust` to avoid a roundtrip in KeyControl
                // which would lead `pitch` != 0
                if (m_keylock.toBool() &&
                        m_keylockMode.get() ==
                                static_cast<double>(KeylockMode::LockCurrentKey)) {
                    m_pitch.set(0.0);
                } else {
                    m_pitchAdjust.set(0.0);
                }
            }
        } else {
            // perform a clone of the given channel

            // Don't touch the rate_ratio if it is follower under sync control
            // During sync this is applied to all synced decks
            if (ControlObject::get(ConfigKey(getGroup(), "sync_mode")) !=
                    static_cast<double>(SyncMode::Follower)) {
                m_rateRatio.set(ControlObject::get(ConfigKey(
                        m_pChannelToCloneFrom->getGroup(), "rate_ratio")));
            }

            // copy pitch
            m_pitchAdjust.set(ControlObject::get(ConfigKey(
                    m_pChannelToCloneFrom->getGroup(), "pitch_adjust")));

            // copy the loop state
            if (ControlObject::get(
                        ConfigKey(m_pChannelToCloneFrom->getGroup(), "loop_enabled")) == 1.0 &&
                    ControlObject::get(ConfigKey(getGroup(), "loop_enabled")) != 1.0) {
                // trigger (set 1, then 0) in order to avoid a stuck "reloop_toggle" button
                ControlObject::set(ConfigKey(getGroup(), "reloop_toggle"), 1.0);
                ControlObject::set(ConfigKey(getGroup(), "reloop_toggle"), 0.0);
            }
        }

#ifdef __STEM__
        const auto& stemInfo = pNewTrack->getStemInfo();
        DEBUG_ASSERT(!m_pChannel->isPrimaryDeck() || stemInfo.empty() ||
                static_cast<size_t>(stemInfo.size()) == m_pStemColors.size());

        for (size_t stemIdx = 0; stemIdx < m_pStemColors.size(); stemIdx++) {
            auto color = kNoTrackColor;
            if (stemIdx < static_cast<size_t>(stemInfo.size())) {
                color = trackColorToDouble(mixxx::RgbColor::fromQColor(
                        stemInfo.at(stemIdx).getColor()));
            }
            m_pStemColors[stemIdx]->forceSet(color);
        }
#endif

        emit newTrackLoaded(m_pLoadedTrack);
        emit trackRatingChanged(m_pLoadedTrack->getRating());
    } else {
        // this is the result from an outdated load or unload signal
        // A new load is already pending
        // Ignore this signal and wait for the new one
        qDebug() << "stray BaseTrackPlayerImpl::slotTrackLoaded()";
    }

    m_pChannelToCloneFrom = nullptr;

    // Update the PlayerInfo class that is used in EngineBroadcast to replace
    // the metadata of a stream
    PlayerInfo::instance().setTrackInfo(getGroup(), m_pLoadedTrack);
}

TrackPointer BaseTrackPlayerImpl::getLoadedTrack() const {
    return m_pLoadedTrack;
}

void BaseTrackPlayerImpl::slotCloneDeck() {
    Syncable* syncable = m_pEngineMixer->getEngineSync()->pickNonSyncSyncTarget(m_pChannel);
    if (syncable) {
        slotCloneChannel(syncable->getChannel());
    }
}

void BaseTrackPlayerImpl::slotCloneFromGroup(const QString& group) {
    EngineChannel* pChannel = m_pEngineMixer->getChannel(group);
    if (!pChannel) {
        return;
    }

    slotCloneChannel(pChannel);
}

void BaseTrackPlayerImpl::slotCloneFromDeck(double d) {
    int deck = static_cast<int>(d);
    if (deck < 1) {
        slotCloneDeck();
    } else {
        slotCloneFromGroup(PlayerManager::groupForDeck(deck - 1));
    }
}

void BaseTrackPlayerImpl::slotCloneFromSampler(double d) {
    int sampler = static_cast<int>(d);
    if (sampler >= 1) {
        slotCloneFromGroup(PlayerManager::groupForSampler(sampler - 1));
    }
}

void BaseTrackPlayerImpl::slotCloneChannel(EngineChannel* pChannel) {
    // don't clone from ourselves
    if (!pChannel || pChannel == m_pChannel) {
        return;
    }

    TrackPointer pTrack = pChannel->getEngineBuffer()->getLoadedTrack();
    if (!pTrack) {
        return;
    }

    m_pChannelToCloneFrom = pChannel;
    bool play = ControlObject::toBool(ConfigKey(m_pChannelToCloneFrom->getGroup(), "play"));
    slotLoadTrack(pTrack,
#ifdef __STEM__
            pChannel->getEngineBuffer()->getStemMask(),
#endif
            play);
}

void BaseTrackPlayerImpl::slotLoadTrackFromDeck(double d) {
    int deck = static_cast<int>(d);
    loadTrackFromGroup(PlayerManager::groupForDeck(deck - 1));
}

void BaseTrackPlayerImpl::slotLoadTrackFromPreviewDeck(double d) {
    int deck = static_cast<int>(d);
    loadTrackFromGroup(PlayerManager::groupForPreviewDeck(deck - 1));
}

void BaseTrackPlayerImpl::slotLoadTrackFromSampler(double d) {
    int sampler = static_cast<int>(d);
    loadTrackFromGroup(PlayerManager::groupForSampler(sampler - 1));
}

void BaseTrackPlayerImpl::loadTrackFromGroup(const QString& group) {
    EngineChannel* pChannel = m_pEngineMixer->getChannel(group);
    if (!pChannel) {
        return;
    }

    TrackPointer pTrack = pChannel->getEngineBuffer()->getLoadedTrack();
    if (!pTrack) {
        return;
    }

    slotLoadTrack(pTrack,
#ifdef __STEM__
            mixxx::StemChannelSelection(),
#endif
            false);
}

bool BaseTrackPlayerImpl::isTrackMenuControlAvailable() {
    if (m_pShowTrackMenuControl == nullptr) {
        // Create the control and return true so LegacySkinParser knows it should
        // connect our signal to WTrackProperty.
        m_pShowTrackMenuControl = std::make_unique<ControlPushButton>(
                ConfigKey(getGroup(), "show_track_menu"));
        m_pShowTrackMenuControl->connectValueChangeRequest(
                this,
                [this](double value) {
                    emit trackMenuChangeRequest(value > 0);
                });
        return true;
    } else if (isSignalConnected(
                       QMetaMethod::fromSignal(&BaseTrackPlayer::trackMenuChangeRequest))) {
        // Control exists and we're already connected.
        // This means the request was made while creating the 2nd or later WTrackProperty.
        return false;
    } else {
        // Control already exists but signal is not connected, which is the case
        // after loading a skin. Return true so LegacySkinParser makes a new connection.
        return true;
    }
}

bool BaseTrackPlayerImpl::isTrackCommentEditControlAvailable() {
    if (m_pTrackCommentEditControl == nullptr) {
        // Create the control and return true so LegacySkinParser knows it should
        // connect our signal to WTrackProperty.
        m_pTrackCommentEditControl = std::make_unique<ControlPushButton>(
                ConfigKey(getGroup(), "edit_track_comment"));
        m_pTrackCommentEditControl->connectValueChangeRequest(
                this,
                [this](double value) {
                    if (value > 0) {
                        emit trackCommentEditRequest();
                    }
                });
    }
    return true;
}

bool BaseTrackPlayerImpl::isTrackFileRemoveControlAvailable() {
    if (m_pTrackFileRemoveControl == nullptr) {
        // Create the control and return true so LegacySkinParser knows it should
        // connect our signal to WTrackProperty.
        m_pTrackFileRemoveControl = std::make_unique<ControlPushButton>(
                ConfigKey(getGroup(), "remove_track_file"));
        m_pTrackFileRemoveControl->connectValueChangeRequest(
                this,
                [this](double value) {
                    if (value > 0) {
                        emit trackFileRemoveRequest();
                    }
                });
        return true;
    } else if (isSignalConnected(
                       QMetaMethod::fromSignal(&BaseTrackPlayer::trackFileRemoveRequest))) {
        // Control exists and we're already connected.
        // This means the request was made while creating the 2nd or later WTrackProperty.
        return false;
    } else {
        // Control already exists but signal is not connected, which is the case
        // after loading a skin. Return true so LegacySkinParser makes a new connection.
        return true;
    }
}

void BaseTrackPlayerImpl::slotSetAndConfirmTrackMenuControl(bool visible) {
    VERIFY_OR_DEBUG_ASSERT(m_pShowTrackMenuControl) {
        return;
    }
    m_pShowTrackMenuControl->setAndConfirm(visible ? 1.0 : 0.0);
}

void BaseTrackPlayerImpl::slotSetReplayGain(mixxx::ReplayGain replayGain) {
    // Do not change replay gain when track is playing because
    // this may lead to an unexpected volume change.
    if (m_pPlay->get() == 0.0) {
        setReplayGain(replayGain.getRatio());
    } else {
        m_replaygainPending = true;
    }
}

void BaseTrackPlayerImpl::slotAdjustReplayGain(
        mixxx::ReplayGain replayGain, const QString& requestingPlayerGroup) {
    const double factor = m_replayGain.get() / replayGain.getRatio();
    const double newPregain = m_preGain.get() * factor;

    // There is a very slight chance that there will be a buffer call in between these sets.
    // Therefore, we first adjust the control that is being lowered before the control
    // that is being raised.  Worst case, the volume goes down briefly before rectifying.
    // Only reset Gain if this player requested the change, ie. avoid Gain change
    // in other players this track is loaded to.
    if (factor < 1.0) {
        if (requestingPlayerGroup == m_group) {
            m_preGain.set(newPregain);
        }
        setReplayGain(replayGain.getRatio());
    } else {
        setReplayGain(replayGain.getRatio());
        if (requestingPlayerGroup == m_group) {
            m_preGain.set(newPregain);
        }
    }
}

void BaseTrackPlayerImpl::slotSetTrackColor(const mixxx::RgbColor::optional_t& color) {
    m_pTrackColor->forceSet(trackColorToDouble(color));
}

void BaseTrackPlayerImpl::slotTrackColorSelector(int steps) {
    if (!m_pLoadedTrack || steps == 0) {
        return;
    }

    ColorPaletteSettings colorPaletteSettings(m_pConfig);
    ColorPalette colorPalette = colorPaletteSettings.getTrackColorPalette();
    mixxx::RgbColor::optional_t color = m_pLoadedTrack->getColor();

    while (steps != 0) {
        if (steps > 0) {
            color = colorPalette.nextColor(color);
            steps--;
        } else {
            color = colorPalette.previousColor(color);
            steps++;
        }
    }
    m_pLoadedTrack->setColor(color);
}

void BaseTrackPlayerImpl::slotTrackColorChangeRequest(double v) {
    if (!m_pLoadedTrack) {
        return;
    }

    mixxx::RgbColor::optional_t color = std::nullopt;
    if (v != kNoTrackColor) {
        auto colorCode = static_cast<mixxx::RgbColor::code_t>(v);
        if (!mixxx::RgbColor::isValidCode(colorCode)) {
            return;
        }
        color = mixxx::RgbColor::optional(colorCode);
    }
    m_pLoadedTrack->setColor(color);
}

void BaseTrackPlayerImpl::slotTrackRatingChangeRequest(int rating) {
    if (!m_pLoadedTrack) {
        return;
    }
    if (mixxx::TrackRecord::isValidRating(rating) &&
            rating != m_pLoadedTrack->getRating()) {
        m_pLoadedTrack->setRating(rating);
        emit trackRatingChanged(rating);
    }
}

void BaseTrackPlayerImpl::slotTrackRatingChangeRequestRelative(int change) {
    if (!m_pLoadedTrack) {
        return;
    }
    slotTrackRatingChangeRequest(m_pLoadedTrack->getRating() + change);
}

void BaseTrackPlayerImpl::slotPlayToggled(double value) {
    if (value == 0 && m_replaygainPending) {
        setReplayGain(m_pLoadedTrack->getReplayGain().getRatio());
    }
}

EngineDeck* BaseTrackPlayerImpl::getEngineDeck() const {
    return m_pChannel;
}

void BaseTrackPlayerImpl::setupEqControls() {
    const QString group = kEffectGroupFormat.arg(getGroup());
    m_lowFilter = PollingControlProxy(group, QStringLiteral("parameter1"));
    m_midFilter = PollingControlProxy(group, QStringLiteral("parameter2"));
    m_highFilter = PollingControlProxy(group, QStringLiteral("parameter3"));
    m_lowFilterKill = PollingControlProxy(group, QStringLiteral("button_parameter1"));
    m_midFilterKill = PollingControlProxy(group, QStringLiteral("button_parameter2"));
    m_highFilterKill = PollingControlProxy(group, QStringLiteral("button_parameter3"));
}

void BaseTrackPlayerImpl::slotWaveformZoomValueChangeRequest(double v) {
    if (v <= WaveformWidgetRenderer::s_waveformMaxZoom
            && v >= WaveformWidgetRenderer::s_waveformMinZoom) {
        m_pWaveformZoom->setAndConfirm(v);
    }
}

void BaseTrackPlayerImpl::slotWaveformZoomUp(double pressed) {
    if (pressed <= 0.0) {
        return;
    }

    m_pWaveformZoom->set(m_pWaveformZoom->get() + 1.0);
}

void BaseTrackPlayerImpl::slotWaveformZoomDown(double pressed) {
    if (pressed <= 0.0) {
        return;
    }

    m_pWaveformZoom->set(m_pWaveformZoom->get() - 1.0);
}

void BaseTrackPlayerImpl::slotWaveformZoomSetDefault(double pressed) {
    if (pressed <= 0.0) {
        return;
    }

    double defaultZoom = m_pConfig->getValue(ConfigKey("[Waveform]", "DefaultZoom"),
            WaveformWidgetRenderer::s_waveformDefaultZoom);
    m_pWaveformZoom->set(defaultZoom);
}

void BaseTrackPlayerImpl::slotShiftCuesMillis(double milliseconds) {
    if (!m_pLoadedTrack) {
        return;
    }
    m_pLoadedTrack->shiftCuePositionsMillis(milliseconds);

    // Also shift playpos if paused
    if (!m_pPlay->toBool()) {
        double frames = m_pLoadedTrack->getRecord()
                                .getStreamInfoFromSource()
                                ->getSignalInfo()
                                .millis2frames(milliseconds);
        mixxx::audio::FramePos newPlayPos =
                m_pChannel->getEngineBuffer()->getPlayPos() + frames;
        m_pChannel->getEngineBuffer()->queueNewPlaypos(newPlayPos, EngineBuffer::SEEK_EXACT);
    }
}

void BaseTrackPlayerImpl::slotShiftCuesMillisButton(double value, double milliseconds) {
    if (value <= 0) {
        return;
    }
    slotShiftCuesMillis(milliseconds);
}

void BaseTrackPlayerImpl::slotShiftFocusedHotcueMillis(double milliseconds) {
    if (!m_pLoadedTrack) {
        return;
    }
    // `hotcue_focus` control is 1-based, track hotcues are 0-based
    int hotcueIndex = static_cast<int>(m_focusedHotcueIndexCO.get()) - 1;
    if (hotcueIndex == Cue::kNoHotCue) {
        return;
    }

    if (m_quantizeEnabled.toBool()) {
        m_pLoadedTrack->shiftHotcuePositionBeats(hotcueIndex, milliseconds > 0 ? 1 : -1);
    } else {
        m_pLoadedTrack->shiftHotcuePositionMillis(hotcueIndex, milliseconds);
    }
}

void BaseTrackPlayerImpl::slotShiftFocusedHotcueMillisButton(double value, double milliseconds) {
    if (value <= 0) {
        return;
    }
    slotShiftFocusedHotcueMillis(milliseconds);
}

void BaseTrackPlayerImpl::slotUpdateReplayGainFromPregain(double pressed) {
    if (pressed <= 0) {
        return;
    }
    if (!m_pLoadedTrack) {
        return;
    }
    const double gain = m_preGain.get();
    // Gain is at unity already, ignore and return.
    if (gain == 1.0) {
        return;
    }
    m_pLoadedTrack->adjustReplayGainFromPregain(gain, m_group);
}

void BaseTrackPlayerImpl::setReplayGain(double value) {
    m_replayGain.set(value);
    m_replaygainPending = false;
}
