#include "WindowsLocalMediaSession.h"

#include "platform/PlatformLocalMediaSession.h"

#include <QDebug>

#include <roapi.h>
#include <shcore.h>
#include <shlwapi.h>
#include <systemmediatransportcontrolsinterop.h>
#include <windows.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Storage.Streams.h>

#include <chrono>
#include <limits>
#include <optional>
#include <utility>

namespace Spool {
namespace {
    namespace Media = winrt::Windows::Media;
    namespace Streams = winrt::Windows::Storage::Streams;
    using TimeSpan = winrt::Windows::Foundation::TimeSpan;

    void warn(const char *operation, const winrt::hresult_error& error)
    {
        qWarning() << "Windows media session:" << operation << QString::fromWCharArray(error.message().c_str());
    }

    TimeSpan timelineTime(qint64 milliseconds)
    {
        constexpr qint64 ticksPerMillisecond = 10'000;
        return TimeSpan(
            qMin(milliseconds, std::numeric_limits<qint64>::max() / ticksPerMillisecond) * ticksPerMillisecond);
    }

    winrt::hstring mediaString(const QString& text)
    {
        return winrt::hstring(text.toStdWString());
    }

    Streams::RandomAccessStreamReference thumbnail(const QByteArray& png)
    {
        if (png.isEmpty())
            return nullptr;
        try {
            winrt::com_ptr<IStream> stream;
            stream.attach(
                SHCreateMemStream(reinterpret_cast<const BYTE *>(png.constData()), static_cast<UINT>(png.size())));
            if (!stream)
                winrt::throw_hresult(E_OUTOFMEMORY);
            Streams::IRandomAccessStream randomAccess { nullptr };
            winrt::check_hresult(CreateRandomAccessStreamOverStream(stream.get(), BSOS_DEFAULT,
                winrt::guid_of<Streams::IRandomAccessStream>(), winrt::put_abi(randomAccess)));
            return Streams::RandomAccessStreamReference::CreateFromStream(randomAccess);
        } catch (const winrt::hresult_error& error) {
            warn("set thumbnail", error);
            return nullptr;
        }
    }

    class WinRtApartment final {
    public:
        WinRtApartment()
        {
            HRESULT result = RoInitialize(RO_INIT_SINGLETHREADED);
            // Qt can already own an apartment on this thread.
            if (result == RPC_E_CHANGED_MODE)
                result = RoInitialize(RO_INIT_MULTITHREADED);
            winrt::check_hresult(result);
        }

        ~WinRtApartment()
        {
            RoUninitialize();
        }
    };

    class WindowsLocalMediaSession final : public LocalMediaSessionBackend {
    public:
        explicit WindowsLocalMediaSession(HWND window)
        {
            const auto factory = winrt::get_activation_factory<Media::SystemMediaTransportControls,
                ISystemMediaTransportControlsInterop>();
            winrt::check_hresult(factory->GetForWindow(
                window, winrt::guid_of<Media::ISystemMediaTransportControls>(), winrt::put_abi(m_controls)));
            m_controls.IsEnabled(false);
        }

        void setCommandHandler(LocalMediaCommandHandler handler) override
        {
            removeHandlers();
            try {
                m_buttonToken = m_controls.ButtonPressed(
                    [handler](const auto&, const Media::SystemMediaTransportControlsButtonPressedEventArgs& args) {
                        using Button = Media::SystemMediaTransportControlsButton;
                        switch (args.Button()) {
                        case Button::Play:
                            handler(LocalMediaButton::Play);
                            break;
                        case Button::Pause:
                            handler(LocalMediaButton::Pause);
                            break;
                        case Button::Stop:
                            handler(LocalMediaButton::Stop);
                            break;
                        case Button::Next:
                            handler(LocalMediaButton::Next);
                            break;
                        case Button::Previous:
                            handler(LocalMediaButton::Previous);
                            break;
                        default:
                            break;
                        }
                    });
                m_seekToken = m_controls.PlaybackPositionChangeRequested(
                    [handler](const auto&, const Media::PlaybackPositionChangeRequestedEventArgs& args) {
                        handler(LocalMediaSeek {
                            std::chrono::duration_cast<std::chrono::milliseconds>(args.RequestedPlaybackPosition())
                                .count() });
                    });
                m_rateToken = m_controls.PlaybackRateChangeRequested(
                    [handler = std::move(handler)](
                        const auto&, const Media::PlaybackRateChangeRequestedEventArgs& args) {
                        handler(LocalMediaRate { args.RequestedPlaybackRate() });
                    });
            } catch (const winrt::hresult_error& error) {
                warn("subscribe to controls", error);
            }
        }

        void publish(const LocalMediaSessionState& state, const LocalMediaSessionChanges& changes) override
        {
            try {
                if (changes.metadata)
                    updateMetadata(state.metadata);
                if (changes.controls)
                    updateControls(state);
                if (changes.timeline)
                    updateTimeline(state);
                if (!m_enabled) {
                    m_controls.IsEnabled(true);
                    m_enabled = true;
                }
            } catch (const winrt::hresult_error& error) {
                warn("publish playback", error);
            }
        }

        void clear() override
        {
            removeHandlers();
            m_enabled = false;
            try {
                m_controls.IsEnabled(false);
                m_controls.PlaybackStatus(Media::MediaPlaybackStatus::Closed);
                const auto updater = m_controls.DisplayUpdater();
                updater.ClearAll();
                updater.Update();
                updateTimeline({});
            } catch (const winrt::hresult_error& error) {
                warn("clear playback", error);
            }
        }

    private:
        void removeHandlers()
        {
            if (const auto token = std::exchange(m_buttonToken, std::nullopt))
                m_controls.ButtonPressed(*token);
            if (const auto token = std::exchange(m_seekToken, std::nullopt))
                m_controls.PlaybackPositionChangeRequested(*token);
            if (const auto token = std::exchange(m_rateToken, std::nullopt))
                m_controls.PlaybackRateChangeRequested(*token);
        }

        void updateMetadata(const LocalMediaMetadata& metadata)
        {
            const auto updater = m_controls.DisplayUpdater();
            updater.ClearAll();
            if (metadata.kind == LocalMediaKind::Audio) {
                updater.Type(Media::MediaPlaybackType::Music);
                const auto music = updater.MusicProperties();
                music.Title(mediaString(metadata.title));
                music.Artist(mediaString(metadata.artist));
                music.AlbumTitle(mediaString(metadata.album));
            } else {
                updater.Type(Media::MediaPlaybackType::Video);
                const auto video = updater.VideoProperties();
                video.Title(mediaString(metadata.title));
                video.Subtitle(mediaString(metadata.album));
            }
            if (!metadata.artworkPng.isEmpty())
                updater.Thumbnail(thumbnail(metadata.artworkPng));
            updater.Update();
        }

        void updateControls(const LocalMediaSessionState& state)
        {
            using Status = Media::MediaPlaybackStatus;
            Status status = Status::Changing;
            if (state.status == LocalMediaStatus::Playing)
                status = Status::Playing;
            else if (state.status == LocalMediaStatus::Paused)
                status = Status::Paused;
            m_controls.IsPlayEnabled(true);
            m_controls.IsPauseEnabled(true);
            m_controls.IsStopEnabled(true);
            m_controls.IsNextEnabled(state.canGoNext);
            m_controls.IsPreviousEnabled(state.canGoPrevious);
            m_controls.PlaybackRate(state.rate);
            m_controls.PlaybackStatus(status);
        }

        void updateTimeline(const LocalMediaSessionState& state)
        {
            const Media::SystemMediaTransportControlsTimelineProperties timeline;
            timeline.StartTime(TimeSpan::zero());
            timeline.EndTime(timelineTime(state.durationMs));
            timeline.Position(timelineTime(qMin(state.positionMs, state.durationMs)));
            timeline.MinSeekTime(TimeSpan::zero());
            timeline.MaxSeekTime(state.canSeek ? timelineTime(state.durationMs) : TimeSpan::zero());
            m_controls.UpdateTimelineProperties(timeline);
        }

        WinRtApartment m_apartment;
        Media::SystemMediaTransportControls m_controls { nullptr };
        std::optional<winrt::event_token> m_buttonToken;
        std::optional<winrt::event_token> m_seekToken;
        std::optional<winrt::event_token> m_rateToken;
        bool m_enabled = false;
    };

} // namespace

std::unique_ptr<LocalMediaSessionBackend> createWindowsLocalMediaSession(quintptr windowId)
{
    try {
        return std::make_unique<WindowsLocalMediaSession>(reinterpret_cast<HWND>(windowId));
    } catch (const winrt::hresult_error& error) {
        warn("initialize controls", error);
        return nullptr;
    }
}

} // namespace Spool
