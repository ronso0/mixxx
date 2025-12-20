#include "waveform/renderers/allshader/waveformrenderbeat.h"

#include <qnamespace.h>

#include <QDomNode>
#include <iterator>

#include "engine/engine.h"
#include "moc_waveformrenderbeat.cpp"
#include "rendergraph/geometry.h"
#include "rendergraph/material/rgbamaterial.h"
#include "rendergraph/vertexupdaters/rgbavertexupdater.h"
#include "rendergraph/vertexupdaters/vertexupdater.h"
#include "skin/legacy/skincontext.h"
#include "track/track.h"
#include "waveform/renderers/waveformwidgetrenderer.h"
#include "waveform/waveform.h"
#include "waveform/waveformwidgetfactory.h"
#include "widget/wskincolor.h"

using namespace rendergraph;

namespace allshader {

WaveformRenderBeat::WaveformRenderBeat(WaveformWidgetRenderer* waveformWidget,
        ::WaveformRendererAbstract::PositionSource type)
        : ::WaveformRendererAbstract(waveformWidget),
          m_isSlipRenderer(type == ::WaveformRendererAbstract::Slip),
          m_introStartPosCO(ControlFlag::AllowMissingOrInvalid) {
    initForRectangles<RGBAMaterial>(0);
    setUsePreprocess(true);
}

void WaveformRenderBeat::setup(const QDomNode& node, const SkinContext& skinContext) {
    m_color = QColor(skinContext.selectString(node, QStringLiteral("BeatColor")));
    auto rawDownbeatColor = skinContext.selectString(node, QStringLiteral("DownBeatColor"));
    m_downbeatColor = rawDownbeatColor.isEmpty() ? Qt::red : QColor(rawDownbeatColor);
    m_color = WSkinColor::getCorrectColor(m_color).toRgb();
    m_downbeatColor = WSkinColor::getCorrectColor(m_downbeatColor).toRgb();
    m_introStartPosCO = PollingControlProxy(
            m_pWaveformRenderer->getGroup(), QStringLiteral("intro_start_position"));
}

void WaveformRenderBeat::onSetTrack() {
    if (m_pLoadedTrack) {
        disconnect(m_pLoadedTrack.get(),
                &Track::beatsUpdated,
                this,
                &WaveformRenderBeat::slotBeatsUpdated);
        disconnect(m_pLoadedTrack.get(),
                &Track::cuesUpdated,
                this,
                &WaveformRenderBeat::slotCuesUpdated);
    }

    slotBeatsUpdated();

    const TrackPointer pTrack = m_pWaveformRenderer->getTrackInfo();
    if (!pTrack) {
        return;
    }

    connect(pTrack.get(),
            &Track::beatsUpdated,
            this,
            &WaveformRenderBeat::slotBeatsUpdated);
    connect(pTrack.get(),
            &Track::cuesUpdated,
            this,
            &WaveformRenderBeat::slotCuesUpdated);

    m_pLoadedTrack = pTrack;
    slotBeatsUpdated();
}

void WaveformRenderBeat::slotBeatsUpdated() {
    if (!m_pLoadedTrack) {
        m_pTrackBeats.reset();
        m_introCuePos = mixxx::audio::kInvalidFramePos;
    } else {
        m_pTrackBeats = m_pLoadedTrack->getBeats();
        m_introCuePos = mixxx::audio::FramePos::fromEngineSamplePosMaybeInvalid(
                m_introStartPosCO.get());
    }
    setFirstDownbeatMaybeInvalid();
}

void WaveformRenderBeat::slotCuesUpdated() {
    if (!m_pLoadedTrack) {
        m_pTrackBeats.reset();
        m_introCuePos = mixxx::audio::kInvalidFramePos;
    } else {
        m_pTrackBeats = m_pLoadedTrack->getBeats();
        m_introCuePos = mixxx::audio::FramePos::fromEngineSamplePosMaybeInvalid(
                m_introStartPosCO.get());
    }
    setFirstDownbeatMaybeInvalid();
}

void WaveformRenderBeat::setFirstDownbeatMaybeInvalid() {
    auto introCueBeatPos = m_introCuePos;
    if (m_pTrackBeats && introCueBeatPos.isValid()) {
        introCueBeatPos = m_pTrackBeats->findClosestBeat(introCueBeatPos);
        m_firstDownBeat = m_pTrackBeats->iteratorFrom(introCueBeatPos);
    } else {
        m_firstDownBeat = mixxx::Beats::ConstIterator();
    }
}

void WaveformRenderBeat::draw(QPainter* painter, QPaintEvent* event) {
    Q_UNUSED(painter);
    Q_UNUSED(event);
    DEBUG_ASSERT(false);
}

void WaveformRenderBeat::preprocess() {
    if (!preprocessInner()) {
        geometry().allocate(0);
        markDirtyGeometry();
    }
}

bool WaveformRenderBeat::preprocessInner() {
    if (!m_pTrackBeats ||
            (m_isSlipRenderer && !m_pWaveformRenderer->isSlipActive())) {
        return false;
    }

    const TrackPointer trackInfo = m_pWaveformRenderer->getTrackInfo();

#ifdef __STEM__
    const bool isStemTrack = trackInfo && trackInfo->hasStem() &&
            trackInfo->getWaveform() && trackInfo->getWaveform()->hasStem();
    const bool splitStemTracks = isStemTrack && WaveformWidgetFactory::isCreated() &&
            WaveformWidgetFactory::instance()->isStemSplitTracks();
#else
    constexpr bool splitStemTracks = false;
#endif

    const double trackSamples = m_pWaveformRenderer->getTrackSamples();
    if (trackSamples <= 0.0) {
        return false;
    }

#ifndef __SCENEGRAPH__
    int alpha = m_pWaveformRenderer->getBeatGridAlpha();
    if (alpha == 0) {
        return false;
    }
    m_color.setAlphaF(alpha / 100.0f);
    m_downbeatColor.setAlphaF(alpha / 100.0f);
#endif

    if (!m_color.alpha() && !m_downbeatColor.alpha()) {
        // Don't render the beatgrid lines is there are fully transparent
        return false;
    }

    const qreal devicePixelRatio = m_pWaveformRenderer->getDevicePixelRatio();

    auto positionType = m_isSlipRenderer ? ::WaveformRendererAbstract::Slip
                                         : ::WaveformRendererAbstract::Play;
    const double firstDisplayedPosition =
            m_pWaveformRenderer->getFirstDisplayedPosition(positionType);
    const double lastDisplayedPosition =
            m_pWaveformRenderer->getLastDisplayedPosition(positionType);

    const auto startPosition = mixxx::audio::FramePos::fromEngineSamplePos(
            firstDisplayedPosition * trackSamples);
    const auto endPosition = mixxx::audio::FramePos::fromEngineSamplePos(
            lastDisplayedPosition * trackSamples);

    if (!startPosition.isValid() || !endPosition.isValid()) {
        return false;
    }

    const float rendererBreadth = m_pWaveformRenderer->getBreadth();

    const int numVerticesPerLine = 6; // 2 triangles

    // Count the number of beats in the range to reserve space in the m_vertices vector.
    // Note that we could also use
    //   int numBearsInRange = m_pTrackBeats->numBeatsInRange(startPosition, endPosition);
    // for this, but there have been reports of that method failing with a DEBUG_ASSERT.
    int numBeatsInRange = 0;
    for (auto it = m_pTrackBeats->iteratorFrom(startPosition);
            it != m_pTrackBeats->cend() && *it <= endPosition;
            ++it) {
        numBeatsInRange++;
    }

    const int numBoxesPerBeat = (m_isSlipRenderer && splitStemTracks)
            ? mixxx::kMaxSupportedStems
            : 1;
    const int reserved = numBeatsInRange * numVerticesPerLine * numBoxesPerBeat;
    geometry().allocate(reserved);

    RGBAVertexUpdater vertexUpdater{geometry().vertexDataAs<Geometry::RGBAColoredPoint2D>()};

    const float boxBreadth = splitStemTracks
            ? rendererBreadth / static_cast<float>(mixxx::kMaxSupportedStems)
            : rendererBreadth;

    float beat_r = m_color.redF(), beat_g = m_color.greenF(),
          beat_b = m_color.blueF(), beat_alpha = m_color.alphaF();
    float downbeat_r = m_downbeatColor.redF(),
          downbeat_g = m_downbeatColor.greenF(),
          downbeat_b = m_downbeatColor.blueF(),
          downbeat_alpha = m_downbeatColor.alphaF();

    auto firstDownbeat = m_pTrackBeats->cfirstmarker();

    auto* pWaveformWidgetFactory = WaveformWidgetFactory::instance();
    bool downbeatsEnabled = pWaveformWidgetFactory->getDownbeatsEnabled();
    int downbeatLength = pWaveformWidgetFactory->getDownbeatLength();
    if (downbeatsEnabled && m_firstDownBeat.isValid()) {
        firstDownbeat = m_firstDownBeat;
    }

    for (auto it = m_pTrackBeats->iteratorFrom(startPosition);
            it != m_pTrackBeats->cend() && *it <= endPosition;
            ++it) {
        double beatPosition = it->toEngineSamplePos();
        double xBeatPoint =
                m_pWaveformRenderer->transformSamplePositionInRendererWorld(
                        beatPosition, positionType);

        xBeatPoint = qRound(xBeatPoint * devicePixelRatio) / devicePixelRatio;

        const float x1 = static_cast<float>(xBeatPoint);
        const float x2 = x1 + 1.f;

        if (m_isSlipRenderer && splitStemTracks) {
            for (int stemIdx = 0; stemIdx < mixxx::kMaxSupportedStems; ++stemIdx) {
                const float posy1 = stemIdx * boxBreadth;
                const float posy2 = posy1 + boxBreadth / 2.f;
                if (downbeatsEnabled && std::distance(firstDownbeat, it) % downbeatLength == 0) {
                    vertexUpdater.addRectangleHGradient({x1, posy1},
                            {x2, posy2},
                            {downbeat_r,
                                    downbeat_g,
                                    downbeat_b,
                                    downbeat_alpha},
                            {downbeat_r,
                                    downbeat_g,
                                    downbeat_b,
                                    downbeat_alpha});
                } else {
                    vertexUpdater.addRectangleHGradient({x1, posy1},
                            {x2, posy2},
                            {beat_r, beat_g, beat_b, beat_alpha},
                            {beat_r, beat_g, beat_b, beat_alpha});
                }
            }
        } else {
            const float y2 = m_isSlipRenderer ? rendererBreadth / 2 : rendererBreadth;
            if (downbeatsEnabled && std::distance(firstDownbeat, it) % downbeatLength == 0) {
                vertexUpdater.addRectangleHGradient({x1, 0.f},
                        {x2, y2},
                        {downbeat_r, downbeat_g, downbeat_b, downbeat_alpha},
                        {downbeat_r, downbeat_g, downbeat_b, downbeat_alpha});
            } else {
                vertexUpdater.addRectangleHGradient({x1, 0.f},
                        {x2, y2},
                        {beat_r, beat_g, beat_b, beat_alpha},
                        {beat_r, beat_g, beat_b, beat_alpha});
            }
        }
    }
    markDirtyGeometry();

    DEBUG_ASSERT(reserved == vertexUpdater.index());

    markDirtyMaterial();

    return true;
}

} // namespace allshader
