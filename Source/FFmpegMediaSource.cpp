#include "pch.h"
#include "FFmpegMediaSource.h"
#include "LanguageTagConverter.h"
#include "winrt/impl/Windows.Storage.Streams.0.h"
#include "FFmpegMediaSource.g.cpp"
#include "D3D11VideoSampleProvider.h"
#include "D3D12VideoSampleProvider.h"
#include "H264AVCSampleProvider.h"
#include "UncompressedAudioSampleProvider.h"
#include "UncompressedVideoSampleProvider.h"
#include "HEVCSampleProvider.h"
#include "NALPacketSampleProvider.h"
#include "CodecChecker.h"
#include "MediaSampleProvider.h"
#include "SubtitleProviderSsaAss.h"
#include "SubtitleProviderBitmap.h"
#include "FFmpegReader.h"
#include "PlatformInfo.h"

#ifdef Win32
#include <winrt/Microsoft.Graphics.Display.h>
#endif

void free_buffer(void* lpVoid);

namespace winrt::FFmpegInteropX::implementation
{
    using namespace Windows::Foundation;
    using namespace Windows::Storage::Streams;
    using namespace Windows::Media::Playback;

    // Static functions passed to FFmpeg
    static int FileStreamRead(void* ptr, uint8_t* buf, int bufSize);
    static int InputStreamRead(void* ptr, uint8_t* buf, int bufSize);
    static int64_t FileStreamSeek(void* ptr, int64_t pos, int whence);
    static int IsShuttingDown(void* ptr);

    // Flag for ffmpeg global setup
    static bool isRegistered = false;
    std::mutex isRegisteredMutex;

    FFmpegMediaSource::FFmpegMediaSource(winrt::com_ptr<MediaSourceConfig> const& interopConfig,
         uint64_t windowId, bool useHdr)
        : config(interopConfig)
        , isFirstSeek(true)
        , windowId(windowId)
        , useHdr(useHdr)
    {
        avDict = NULL;
        avHardwareContextD3D11 = NULL;
        avHardwareContextD3D12 = NULL;
        avHardwareContextDefaultD3D11 = NULL;
        avHardwareContextDefaultD3D12 = NULL;
        deviceHandle = NULL;
        deviceManager = NULL;

        if (!isRegistered)
        {
            std::lock_guard lock(isRegisteredMutex);
            if (!isRegistered)
            {
                LanguageTagConverter::Initialize();
                isRegistered = true;
            }
        }
        audioStrInfos = winrt::single_threaded_observable_vector<winrt::FFmpegInteropX::AudioStreamInfo>();
        subtitleStrInfos = winrt::single_threaded_observable_vector<winrt::FFmpegInteropX::SubtitleStreamInfo>();
        videoStrInfos = winrt::single_threaded_observable_vector<winrt::FFmpegInteropX::VideoStreamInfo>();
        if (!config->IsExternalSubtitleParser && !config->IsFrameGrabber)
        {
            metadata = std::shared_ptr<MediaMetadata>(new MediaMetadata());
        }
    }

    FFmpegMediaSource::~FFmpegMediaSource()
    {
        Close();
    }

    winrt::com_ptr<FFmpegMediaSource> FFmpegMediaSource::CreateFromStream(
        IRandomAccessStream const& stream,
        winrt::com_ptr<MediaSourceConfig> const& config,
        uint64_t windowId,
        bool useHdr)
    {
        auto interopMSS = winrt::make_self<FFmpegMediaSource>(config, windowId, useHdr);
        auto hr = interopMSS->CreateMediaStreamSource(stream);
        if (!SUCCEEDED(hr))
        {
            throw_hresult(hr);
        }
        return interopMSS;
    }

    winrt::com_ptr<FFmpegMediaSource> FFmpegMediaSource::CreateFromInputStream(
        IInputStream const& stream,
        winrt::com_ptr<MediaSourceConfig> const& config,
        uint64_t windowId,
        bool useHdr)
    {
        auto interopMSS = winrt::make_self<FFmpegMediaSource>(config, windowId, useHdr);
        auto hr = interopMSS->CreateMediaStreamSource(stream);
        if (!SUCCEEDED(hr))
        {
            throw_hresult(hr);
        }
        return interopMSS;
    }

    winrt::com_ptr<FFmpegMediaSource> FFmpegMediaSource::CreateFromUri(
        hstring const& uri,
        winrt::com_ptr<MediaSourceConfig> const& config,
        uint64_t windowId,
        bool useHdr)
    {
        auto interopMSS = winrt::make_self<FFmpegMediaSource>(config, windowId, useHdr);
        auto hr = interopMSS->CreateMediaStreamSource(uri);
        if (!SUCCEEDED(hr))
        {
            throw_hresult(hr);
        }
        return interopMSS;
    }

    HRESULT FFmpegMediaSource::CreateMediaStreamSource(IRandomAccessStream const& stream)
    {
        HRESULT hr = S_OK;
        if (!stream)
        {
            hr = E_INVALIDARG;
        }

        if (SUCCEEDED(hr))
        {
            // Convert asynchronous IRandomAccessStream to synchronous IStream. This API requires shcore.h and shcore.lib
            //
            //
            hr = CreateStreamOverRandomAccessStream(reinterpret_cast<::IUnknown*>(winrt::get_abi(stream)), IID_PPV_ARGS(&fileStreamData));

        }

        unsigned char* fileStreamBuffer = NULL;
        if (SUCCEEDED(hr))
        {
            // Setup FFmpeg custom IO to access file as stream. This is necessary when accessing any file outside of app installation directory and appdata folder.
            // Credit to Philipp Sch http://www.codeproject.com/Tips/489450/Creating-Custom-FFmpeg-IO-Context
            fileStreamBuffer = (unsigned char*)av_malloc(config->General().FileStreamReadSize());
            if (fileStreamBuffer == nullptr)
            {
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            avIOCtx = avio_alloc_context(fileStreamBuffer, config->General().FileStreamReadSize(), 0, (void*)winrt::get_abi(this), FileStreamRead, 0, FileStreamSeek);
            if (avIOCtx == nullptr)
            {
                av_free(fileStreamBuffer);
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            avFormatCtx = avformat_alloc_context();
            if (avFormatCtx == nullptr)
            {
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            // Populate AVDictionary avDict based on PropertySet ffmpegOptions. List of options can be found in https://www.ffmpeg.org/ffmpeg-protocols.html
            hr = ParseOptions(config->FFmpegOptions());
        }


        if (SUCCEEDED(hr))
        {
            // Populate AVDictionary avDict based on additional ffmpegOptions. List of options can be found in https://www.ffmpeg.org/ffmpeg-protocols.html
            hr = ParseOptions(config->AdditionalFFmpegSubtitleOptions);
        }

        if (SUCCEEDED(hr))
        {
            // Register callback for fast dispose
            avFormatCtx->interrupt_callback.callback = IsShuttingDown;
            avFormatCtx->interrupt_callback.opaque = this;
        }

        if (SUCCEEDED(hr))
        {
            avFormatCtx->pb = avIOCtx;
            avFormatCtx->flags |= AVFMT_FLAG_CUSTOM_IO;
            // Open media file using custom IO setup above instead of using file name. Opening a file using file name will invoke fopen C API call that only have
            // access within the app installation directory and appdata folder. Custom IO allows access to file selected using FilePicker dialog.
            if (avformat_open_input(&avFormatCtx, "", NULL, &avDict) < 0)
            {
                hr = E_FAIL; // Error opening file
            }

            // avDict is not NULL only when there is an issue with the given ffmpegOptions such as invalid key, value type etc. Iterate through it to see which one is causing the issue.
            if (avDict != nullptr)
            {
                DebugMessage(L"Invalid FFmpeg option(s)");
                av_dict_free(&avDict);

                avDict = nullptr;
            }
        }

        if (SUCCEEDED(hr))
        {
            hr = InitFFmpegContext();
        }

        return hr;
    }

    HRESULT FFmpegMediaSource::CreateMediaStreamSource(IInputStream const& stream)
    {
        HRESULT hr = S_OK;
        if (!stream)
        {
            hr = E_INVALIDARG;
        }

        inputStream = stream;

        unsigned char* fileStreamBuffer = NULL;
        if (SUCCEEDED(hr))
        {
            // Setup FFmpeg custom IO to access file as stream. This is necessary when accessing any file outside of app installation directory and appdata folder.
            // Credit to Philipp Sch http://www.codeproject.com/Tips/489450/Creating-Custom-FFmpeg-IO-Context
            fileStreamBuffer = (unsigned char*)av_malloc(config->General().FileStreamReadSize());
            if (fileStreamBuffer == nullptr)
            {
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            avIOCtx = avio_alloc_context(fileStreamBuffer, config->General().FileStreamReadSize(), 0, (void*)winrt::get_abi(this), InputStreamRead, 0, 0);
            if (avIOCtx == nullptr)
            {
                av_free(fileStreamBuffer);
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            avFormatCtx = avformat_alloc_context();
            if (avFormatCtx == nullptr)
            {
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            // Populate AVDictionary avDict based on PropertySet ffmpegOptions. List of options can be found in https://www.ffmpeg.org/ffmpeg-protocols.html
            hr = ParseOptions(config->FFmpegOptions());
        }


        if (SUCCEEDED(hr))
        {
            // Populate AVDictionary avDict based on additional ffmpegOptions. List of options can be found in https://www.ffmpeg.org/ffmpeg-protocols.html
            hr = ParseOptions(config->AdditionalFFmpegSubtitleOptions);
        }

        if (SUCCEEDED(hr))
        {
            // Register callback for fast dispose
            avFormatCtx->interrupt_callback.callback = IsShuttingDown;
            avFormatCtx->interrupt_callback.opaque = this;
        }

        if (SUCCEEDED(hr))
        {
            avFormatCtx->pb = avIOCtx;
            avFormatCtx->flags |= AVFMT_FLAG_CUSTOM_IO;
            // Open media file using custom IO setup above instead of using file name. Opening a file using file name will invoke fopen C API call that only have
            // access within the app installation directory and appdata folder. Custom IO allows access to file selected using FilePicker dialog.
            if (avformat_open_input(&avFormatCtx, "", NULL, &avDict) < 0)
            {
                hr = E_FAIL; // Error opening file
            }

            // avDict is not NULL only when there is an issue with the given ffmpegOptions such as invalid key, value type etc. Iterate through it to see which one is causing the issue.
            if (avDict != nullptr)
            {
                DebugMessage(L"Invalid FFmpeg option(s)");
                av_dict_free(&avDict);

                avDict = nullptr;
            }
        }

        if (SUCCEEDED(hr))
        {
            hr = InitFFmpegContext();
        }

        return hr;
    }

    HRESULT FFmpegMediaSource::CreateMediaStreamSource(hstring const& uri)
    {
        HRESULT hr = S_OK;
        if (uri.empty())
        {
            hr = E_INVALIDARG;
        }

        if (SUCCEEDED(hr))
        {
            avFormatCtx = avformat_alloc_context();
            if (avFormatCtx == nullptr)
            {
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            // Populate AVDictionary avDict based on PropertySet ffmpegOptions. List of options can be found in https://www.ffmpeg.org/ffmpeg-protocols.html
            hr = ParseOptions(config->FFmpegOptions());
        }

        if (SUCCEEDED(hr))
        {
            // Register callback for fast dispose
            avFormatCtx->interrupt_callback.callback = IsShuttingDown;
            avFormatCtx->interrupt_callback.opaque = this;
        }

        if (SUCCEEDED(hr))
        {
            auto charStr = StringUtils::PlatformStringToUtf8String(uri);

            // Open media in the given URI using the specified options
            if (avformat_open_input(&avFormatCtx, charStr.c_str(), NULL, &avDict) < 0)
            {
                hr = E_FAIL; // Error opening file
            }

            // avDict is not NULL only when there is an issue with the given ffmpegOptions such as invalid key, value type etc. Iterate through it to see which one is causing the issue.
            if (avDict != nullptr)
            {
                DebugMessage(L"Invalid FFmpeg option(s)");
                av_dict_free(&avDict);
                avDict = nullptr;
            }
        }

        if (SUCCEEDED(hr))
        {
            hr = InitFFmpegContext();
        }

        return hr;
    }

    void FFmpegMediaSource::OnPresentationModeChanged(MediaPlaybackTimedMetadataTrackList const& sender, TimedMetadataPresentationModeChangedEventArgs const& args)
    {
        UNREFERENCED_PARAMETER(sender);
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        int index = 0;
        for (auto& stream : subtitleStreamProviders)
        {
            if (stream->SubtitleTrack == args.Track())
            {
                auto mode = args.NewPresentationMode();
                if (mode == TimedMetadataTrackPresentationMode::Disabled || mode == TimedMetadataTrackPresentationMode::Hidden)
                {
                    stream->DisableStream();
                }
                else
                {
                    stream->EnableStream();
                }
            }
            index++;
        }
    }

    void FFmpegMediaSource::OnAudioTracksChanged(MediaPlaybackItem const& sender, IVectorChangedEventArgs const& args)
    {
        UNREFERENCED_PARAMETER(args);
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        if (sender.AudioTracks().Size() == AudioStreams().Size())
        {
            for (unsigned int i = 0; i < AudioStreams().Size(); i++)
            {
                auto track = sender.AudioTracks().GetAt(i);
                auto info = AudioStreams().GetAt(i);
                if (!info.Name().empty())
                {
                    track.Label(info.Name());
                }
                else if (!info.Language().empty())
                {
                    track.Label(info.Language());
                }
            }
        }
    }

    void FFmpegMediaSource::InitializePlaybackItem(MediaPlaybackItem const& playbackItem)
    {
        audioTracksChangedToken = playbackItem.AudioTracksChanged({ get_weak(), &FFmpegInteropX::implementation::FFmpegMediaSource::OnAudioTracksChanged });
        subtitlePresentationModeChangedToken = playbackItem.TimedMetadataTracks().PresentationModeChanged({ get_weak(), &FFmpegInteropX::implementation::FFmpegMediaSource::OnPresentationModeChanged });

        if (config->Subtitles().AutoSelectForcedSubtitles())
        {
            int index = 0;
            for (auto stream : subtitleStreamInfos)
            {
                if (stream.IsForced())
                {
                    playbackItem.TimedMetadataTracks().SetPresentationMode(index, TimedMetadataTrackPresentationMode::PlatformPresented);
                    break;
                }

                index++;
            }
        }

        for (auto& stream : subtitleStreamProviders)
        {
            stream->PlaybackItemWeak = playbackItem;
        }

        playbackItemWeak = playbackItem;
    }

    IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> FFmpegMediaSource::CreateFromStreamInternalAsync(
        IRandomAccessStream stream, FFmpegInteropX::MediaSourceConfig config, uint64_t windowId)
    {
        winrt::apartment_context caller; // Capture calling context.
        auto configImpl = config.as<winrt::FFmpegInteropX::implementation::MediaSourceConfig>();
        bool useHdr = false;
        CheckUseHdr(configImpl, IsOnUIThread(), useHdr, windowId);
        co_await winrt::resume_background();
        auto result = CreateFromStream(stream, configImpl, windowId, useHdr);
        co_await caller;
        co_return result.as<FFmpegInteropX::FFmpegMediaSource>();
    }

    IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> FFmpegMediaSource::CreateFromInputStreamInternalAsync(
        IInputStream stream, FFmpegInteropX::MediaSourceConfig config, uint64_t windowId)
    {
        winrt::apartment_context caller; // Capture calling context.
        auto configImpl = config.as<winrt::FFmpegInteropX::implementation::MediaSourceConfig>();
        bool useHdr = false;
        CheckUseHdr(configImpl, IsOnUIThread(), useHdr, windowId);
        co_await winrt::resume_background();
        auto result = CreateFromInputStream(stream, configImpl, windowId, useHdr);
        co_await caller;
        co_return result.as<FFmpegInteropX::FFmpegMediaSource>();
    }

    IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> FFmpegMediaSource::CreateFromUriInternalAsync(
        hstring uri, FFmpegInteropX::MediaSourceConfig config, uint64_t windowId)
    {
        winrt::apartment_context caller; // Capture calling context.
        auto configImpl = config.as<winrt::FFmpegInteropX::implementation::MediaSourceConfig>();
        bool useHdr = false;
        CheckUseHdr(configImpl, IsOnUIThread(), useHdr, windowId);
        co_await winrt::resume_background();
        auto result = CreateFromUri(uri, configImpl, windowId, useHdr);
        co_await caller;
        co_return result.as<FFmpegInteropX::FFmpegMediaSource>();
    }

    bool FFmpegMediaSource::IsOnUIThread()
    {
#ifdef Win32
        if (PlatformInfo::IsWinUI())
        {
            return DispatcherQueue::GetForCurrentThread() != nullptr;
        }
        return winrt::Windows::System::DispatcherQueue::GetForCurrentThread() != nullptr;
#else
        return DispatcherQueue::GetForCurrentThread() != nullptr;
#endif
    }

    static int is_hwaccel_pix_fmt(enum AVPixelFormat pix_fmt)
    {
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(pix_fmt);
        return desc->flags & AV_PIX_FMT_FLAG_HWACCEL;
    }


    HRESULT FFmpegMediaSource::InitFFmpegContext()
    {
        HRESULT hr = S_OK;

        if (SUCCEEDED(hr))
        {
            if (avformat_find_stream_info(avFormatCtx, NULL) < 0)
            {
                hr = E_FAIL; // Error finding info
            }
        }

        if (SUCCEEDED(hr))
        {
            m_pReader = std::shared_ptr<FFmpegReader>(new FFmpegReader(avFormatCtx, &sampleProviders, config.as<FFmpegInteropX::MediaSourceConfig>()));
            if (m_pReader == nullptr)
            {
                hr = E_OUTOFMEMORY;
            }
        }

        // do not use start time for pure subtitle files
        if (config->IsExternalSubtitleParser && avFormatCtx->nb_streams == 1)
        {
            avFormatCtx->start_time = AV_NOPTS_VALUE;
        }

        const AVCodec* avVideoCodec;
        auto videoStreamIndex = av_find_best_stream(avFormatCtx, AVMEDIA_TYPE_VIDEO, -1, -1, &avVideoCodec, 0);
        auto audioStreamIndex = av_find_best_stream(avFormatCtx, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
        auto subtitleStreamIndex = av_find_best_stream(avFormatCtx, AVMEDIA_TYPE_SUBTITLE, -1, -1, NULL, 0);

        attachedFileHelper = shared_ptr<AttachedFileHelper>(new AttachedFileHelper(config.as<winrt::FFmpegInteropX::MediaSourceConfig>()));

        // first parse attached files, so they are available for subtitle streams during initialize
        if (config->Subtitles().UseEmbeddedSubtitleFonts())
        {
            for (unsigned int index = 0; index < avFormatCtx->nb_streams; index++)
            {
                auto avStream = avFormatCtx->streams[index];
                if (avStream->codecpar->codec_type == AVMEDIA_TYPE_ATTACHMENT)
                {
                    auto fileName = av_dict_get(avStream->metadata, "filename", NULL, 0);
                    auto mimetype = av_dict_get(avStream->metadata, "mimetype", NULL, 0);
                    if (fileName && avStream->codecpar->extradata && avStream->codecpar->extradata_size > 0)
                    {
                        auto name = StringUtils::Utf8ToPlatformString(fileName->value);
                        auto mime = mimetype ? StringUtils::Utf8ToPlatformString(mimetype->value) : L"";

                        auto file = std::shared_ptr<AttachedFile>(new AttachedFile(name, mime, avStream));
                        attachedFileHelper->AddAttachedFile(file);
                    }
                }
            }
        }

        for (int index = 0; index < (int)avFormatCtx->nb_streams; index++)
        {
            auto avStream = avFormatCtx->streams[index];
            avStream->discard = AVDISCARD_ALL; // all streams are disabled until we enable them

            std::shared_ptr<MediaSampleProvider> stream = nullptr;

            if (avStream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && !config->IsFrameGrabber && !config->IsExternalSubtitleParser)
            {
                stream = CreateAudioStream(avStream, index);
                if (stream)
                {
                    if (index == audioStreamIndex)
                    {
                        stream->AudioInfo().as<implementation::AudioStreamInfo>()->SetDefault();
                        currentAudioStream = stream;
                        audioStrInfos.InsertAt(0, stream->AudioInfo());
                        audioStreams.insert(audioStreams.begin(), stream);
                    }
                    else
                    {
                        audioStrInfos.Append(stream->AudioInfo());
                        audioStreams.push_back(stream);
                    }
                }
            }
            else if (avStream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && avStream->disposition == AV_DISPOSITION_ATTACHED_PIC && !thumbnailData && !config->IsExternalSubtitleParser)
            {
                thumbnailData = ExtractThumbnail(avStream);
            }
            else if (avStream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !config->IsExternalSubtitleParser)
            {
                stream = CreateVideoStream(avStream, index);
                if (stream)
                {
                    if (index == videoStreamIndex)
                    {
                        stream->VideoInfo().as<implementation::VideoStreamInfo>()->isDefault = true;
                        currentVideoStream = stream;
                        videoStreams.insert(videoStreams.begin(), stream);
                        videoStrInfos.InsertAt(0, stream->VideoInfo());
                    }
                    else
                    {
                        videoStreams.push_back(stream);
                        videoStrInfos.Append(stream->VideoInfo());
                    }
                }
            }
            else if (avStream->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE)
            {
                stream = CreateSubtitleSampleProvider(avStream, index);
                if (stream)
                {
                    if (index == subtitleStreamIndex)
                    {
                        stream->SubtitleInfo().as<implementation::SubtitleStreamInfo>()->SetDefault();
                        subtitleStrInfos.InsertAt(0, stream->SubtitleInfo());
                        subtitleStreamProviders.insert(subtitleStreamProviders.begin(), (std::reinterpret_pointer_cast<SubtitleProvider>(stream)));
                    }
                    else
                    {
                        subtitleStrInfos.Append(stream->SubtitleInfo());
                        subtitleStreamProviders.push_back((std::reinterpret_pointer_cast<SubtitleProvider>(stream)));
                    }

                    // enable all subtitle streams for external subtitle parsing
                    if (config->IsExternalSubtitleParser)
                    {
                        (std::reinterpret_pointer_cast<SubtitleProvider>(stream))->EnableStream();
                    }
                }
            }

            sampleProviders.push_back(stream);
        }

        if (!currentAudioStream && audioStreams.size() > 0)
        {
            currentAudioStream = audioStreams[0];
        }
        if (!currentVideoStream && videoStreams.size() > 0)
        {
            currentVideoStream = videoStreams[0];
        }

        if (currentVideoStream)
        {
            currentVideoStream->EnableStream();
            currentVideoStreamInfo = currentVideoStream->VideoInfo();
        }

        if (currentAudioStream)
        {
            currentAudioStream->EnableStream();
            currentAudioStreamInfo = currentAudioStream->AudioInfo();
        }

        audioStreamInfos = audioStrInfos.GetView();
        subtitleStreamInfos = subtitleStrInfos.GetView();
        videoStreamInfos = videoStrInfos.GetView();



        if (currentVideoStream)
        {
            auto videoDescriptor = (currentVideoStream->StreamDescriptor().as<VideoStreamDescriptor>());
            auto encodingProperties = videoDescriptor.EncodingProperties();
            auto pixelAspect = (double)encodingProperties.PixelAspectRatio().Numerator() / encodingProperties.PixelAspectRatio().Denominator();
            auto videoAspect = ((double)encodingProperties.Width() / encodingProperties.Height()) / pixelAspect;
            for (auto& stream : subtitleStreamProviders)
            {
                stream->NotifyVideoFrameSize(encodingProperties.Width(), encodingProperties.Height(), videoAspect);
            }
        }

        if (SUCCEEDED(hr))
        {
            // Convert media duration from AV_TIME_BASE to TimeSpan unit
            mediaDuration = TimeSpan(LONGLONG(avFormatCtx->duration * 10000000 / double(AV_TIME_BASE)));

            auto title = av_dict_get(avFormatCtx->metadata, "title", NULL, 0);
            auto titleStr = title ? StringUtils::Utf8ToPlatformString(title->value) : L"";
            auto codecStr = StringUtils::Utf8ToPlatformString(avFormatCtx->iformat->name);
            formatInfo = winrt::FFmpegInteropX::FormatInfo(titleStr, codecStr, mediaDuration, avFormatCtx->bit_rate);

            auto chapters = winrt::single_threaded_observable_vector<winrt::FFmpegInteropX::ChapterInfo>();
            if (avFormatCtx->chapters && avFormatCtx->nb_chapters > 1)
            {
                for (size_t i = 0; i < avFormatCtx->nb_chapters; i++)
                {
                    auto chapter = avFormatCtx->chapters[i];
                    auto entry = av_dict_get(chapter->metadata, "title", NULL, AV_DICT_IGNORE_SUFFIX);
                    if (entry)
                    {
                        auto chapterTitle = StringUtils::Utf8ToPlatformString(entry->value);
                        TimeSpan start{ (long long)((chapter->start / (double)chapter->time_base.den) * chapter->time_base.num * 10000000) };
                        TimeSpan duration{ (long long)(((chapter->end - chapter->start) / (double)chapter->time_base.den) * chapter->time_base.num * 10000000) };

                        // compensate for start time offset
                        if (avFormatCtx->start_time != AV_NOPTS_VALUE)
                        {
                            start = TimeSpan(start.count() - (avFormatCtx->start_time * 10));
                        }

                        // cut off negative start times
                        if (start.count() < 0)
                        {
                            duration = TimeSpan(duration.count() + start.count());
                            start = TimeSpan(0);
                        }

                        if (duration.count() > 0)
                        {
                            auto chapInfo = winrt::FFmpegInteropX::ChapterInfo(chapterTitle, start, duration);
                            chapters.Append(chapInfo);
                        }
                    }
                }
            }
            chapterInfos = chapters.GetView();
        }

        if (!config->Video().FFmpegVideoFilters().empty())
        {
            SetFFmpegVideoFilters(config->Video().FFmpegVideoFilters());
        }

        if (!config->Audio().FFmpegAudioFilters().empty())
        {
            SetFFmpegAudioFilters(config->Audio().FFmpegAudioFilters());
        }

        return hr;
    }

    MediaStreamSource FFmpegMediaSource::CreateMediaStreamSource()
    {
        MediaStreamSource mss = nullptr;

        if (currentVideoStream && currentAudioStream)
        {
            mss = MediaStreamSource(currentVideoStream->StreamDescriptor(), currentAudioStream->StreamDescriptor());
        }
        else if (currentAudioStream)
        {
            mss = MediaStreamSource(currentAudioStream->StreamDescriptor());
        }
        else if (currentVideoStream)
        {
            mss = MediaStreamSource(currentVideoStream->StreamDescriptor());
        }
        else if (subtitleStreamProviders.size() == 0 || !config->IsExternalSubtitleParser)
        {
            //only fail if there are no media streams (audio, video, or subtitle)
            throw_hresult(E_FAIL);
        }

        for (auto& stream : audioStreams)
        {
            if (stream != currentAudioStream)
            {
                mss.AddStreamDescriptor(stream->StreamDescriptor());
            }
        }

        for (auto& stream : videoStreams)
        {
            if (stream != currentVideoStream)
            {
                mss.AddStreamDescriptor(stream->StreamDescriptor());
            }
        }

        mss.BufferTime(TimeSpan{ 0 });

        //support playback rate
        auto maxSupportedPlaybackRate = config->General().MaxSupportedPlaybackRate();
        if (maxSupportedPlaybackRate > 1.0)
        {
            mss.MaxSupportedPlaybackRate(winrt::box_value(maxSupportedPlaybackRate).as<Windows::Foundation::IReference<double>>());
        }

        if (mediaDuration.count() > 0)
        {
            mss.Duration(mediaDuration);
            mss.CanSeek(true);
        }

        mssWeak = mss;

        // Using strong reference here to keep our instance alive as long as playback is active.
        // To avoid circular references, we store MSS and MediaPlaybackItem only as weak references.
        startingRequestedToken = mss.Starting({ get_strong(), &FFmpegMediaSource::OnStarting });
        sampleRequestedToken = mss.SampleRequested({ get_strong(), &FFmpegMediaSource::OnSampleRequested });
        switchStreamRequestedToken = mss.SwitchStreamsRequested({ get_strong(), &FFmpegMediaSource::OnSwitchStreamsRequested });
        closeToken = mss.Closed({ get_strong(), &FFmpegMediaSource::MediaStreamSourceClosed });

        return mss;
    }


    std::shared_ptr<SubtitleProvider> FFmpegMediaSource::CreateSubtitleSampleProvider(AVStream* avStream, int index)
    {
        HRESULT hr = S_OK;
        std::shared_ptr<SubtitleProvider> avSubsStream = nullptr;
        auto avSubsCodec = avcodec_find_decoder(avStream->codecpar->codec_id);
        if (avSubsCodec)
        {
            // allocate a new decoding context
            auto avSubsCodecCtx = avcodec_alloc_context3(avSubsCodec);
            if (!avSubsCodecCtx)
            {
                DebugMessage(L"Could not allocate a decoding context\n");
                hr = E_OUTOFMEMORY;
            }

            // Apply subtitle characte encoding for external subs
            if (config->IsExternalSubtitleParser)
            {
                auto subtitleEncoding = config->Subtitles().ExternalSubtitleEncoding();
                if (!subtitleEncoding && (streamEncoding == TextEncodingDetect::ANSI || streamEncoding == TextEncodingDetect::ASCII))
                {
                    subtitleEncoding = config->Subtitles().ExternalSubtitleAnsiEncoding();
                }

                auto useUtf8 =
                    (!subtitleEncoding && (streamEncoding == TextEncodingDetect::UTF8_BOM || streamEncoding == TextEncodingDetect::UTF8_NOBOM)) ||
                    (subtitleEncoding && subtitleEncoding.WindowsCodePage() == 65001);
                if (useUtf8)
                {
                    // special case for utf8
                    if (av_opt_set(avSubsCodecCtx, "sub_charenc", "utf8", AV_OPT_SEARCH_CHILDREN) < 0)
                    {
                        DebugMessage(L"Could not set sub_charenc on subtitle provider\n");
                    }
                    if (av_opt_set_int(avSubsCodecCtx, "sub_charenc_mode", FF_SUB_CHARENC_MODE_IGNORE, AV_OPT_SEARCH_CHILDREN) < 0)
                    {
                        DebugMessage(L"Could not set sub_charenc_mode on subtitle provider\n");
                    }
                }
                else if (subtitleEncoding)
                {
                    // other encodings need conversion
                    hstring key = subtitleEncoding.Name();
                    std::string keyA = StringUtils::PlatformStringToUtf8String(key);
                    const char* keyChar = keyA.c_str();

                    if (av_opt_set(avSubsCodecCtx, "sub_charenc", keyChar, AV_OPT_SEARCH_CHILDREN) < 0)
                    {
                        DebugMessage(L"Could not set sub_charenc on subtitle provider\n");
                    }
                    if (av_opt_set_int(avSubsCodecCtx, "sub_charenc_mode", FF_SUB_CHARENC_MODE_AUTOMATIC, AV_OPT_SEARCH_CHILDREN) < 0)
                    {
                        DebugMessage(L"Could not set sub_charenc_mode on subtitle provider\n");
                    }
                }
                else
                {
                    // no encoding detected or set: leave ffmpeg default behavior.
                }
            }

            if (SUCCEEDED(hr))
            {
                // initialize the stream parameters with demuxer information
                if (avcodec_parameters_to_context(avSubsCodecCtx, avStream->codecpar) < 0)
                {
                    hr = E_FAIL;
                }

                if (SUCCEEDED(hr))
                {
                    if (avcodec_open2(avSubsCodecCtx, avSubsCodec, NULL) < 0)
                    {
                        hr = E_FAIL;
                    }
                    else
                    {
                        if ((avSubsCodecCtx->codec_descriptor->props & AV_CODEC_PROP_TEXT_SUB) == AV_CODEC_PROP_TEXT_SUB)
                        {
                            avSubsStream = std::shared_ptr<SubtitleProvider>(new SubtitleProviderSsaAss(m_pReader, avFormatCtx, avSubsCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, attachedFileHelper));
                        }
                        else if ((avSubsCodecCtx->codec_descriptor->props & AV_CODEC_PROP_BITMAP_SUB) == AV_CODEC_PROP_BITMAP_SUB)
                        {
                            avSubsStream = std::shared_ptr<SubtitleProvider>(new SubtitleProviderBitmap(m_pReader, avFormatCtx, avSubsCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index));
                        }
                        else
                        {
                            hr = E_FAIL;
                        }
                    }
                }
            }

            if (SUCCEEDED(hr))
            {
                avSubsStream->SetStreamDelay(config->Subtitles().DefaultSubtitleDelay());
                hr = avSubsStream->Initialize();
            }

            if (FAILED(hr))
            {
                avSubsStream = nullptr;
            }

            // free codec context if failed
            if (!avSubsStream && avSubsCodecCtx)
            {
                avcodec_free_context(&avSubsCodecCtx);
            }
        }
        else
        {
            DebugMessage(L"Could not find decoder\n");
        }

        return avSubsStream;
    }


    std::shared_ptr<MediaSampleProvider> FFmpegMediaSource::CreateAudioStream(AVStream* avStream, int index)
    {
        HRESULT hr = S_OK;
        std::shared_ptr<MediaSampleProvider> audioStream = nullptr;
        auto avAudioCodec = avcodec_find_decoder(avStream->codecpar->codec_id);
        if (avAudioCodec)
        {
            // allocate a new decoding context
            auto avAudioCodecCtx = avcodec_alloc_context3(avAudioCodec);
            if (!avAudioCodecCtx)
            {
                DebugMessage(L"Could not allocate a decoding context\n");
                hr = E_OUTOFMEMORY;
            }

            if (SUCCEEDED(hr))
            {
                // initialize the stream parameters with demuxer information
                if (avcodec_parameters_to_context(avAudioCodecCtx, avStream->codecpar) < 0)
                {
                    hr = E_FAIL;
                }

                if (SUCCEEDED(hr))
                {
                    if (avAudioCodecCtx->sample_fmt == AV_SAMPLE_FMT_S16P)
                    {
                        avAudioCodecCtx->request_sample_fmt = AV_SAMPLE_FMT_S16;
                    }
                    else if (avAudioCodecCtx->sample_fmt == AV_SAMPLE_FMT_S32P)
                    {
                        avAudioCodecCtx->request_sample_fmt = AV_SAMPLE_FMT_S32;
                    }
                    else if (avAudioCodecCtx->sample_fmt == AV_SAMPLE_FMT_FLTP)
                    {
                        avAudioCodecCtx->request_sample_fmt = AV_SAMPLE_FMT_FLT;
                    }

                    // enable multi threading
                    unsigned threads = std::thread::hardware_concurrency();
                    if (threads > 0)
                    {
                        avAudioCodecCtx->thread_count = config->Audio().MaxDecoderThreads() == 0 ? threads : min((int)threads, config->Audio().MaxDecoderThreads());
                        avAudioCodecCtx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
                    }

                    if (avcodec_open2(avAudioCodecCtx, avAudioCodec, NULL) < 0)
                    {
                        hr = E_FAIL;
                    }
                    else if (avAudioCodecCtx->sample_fmt == AV_SAMPLE_FMT_NONE)
                    {
                        hr = E_FAIL;
                    }
                    else
                    {
                        // Detect audio format and create audio stream descriptor accordingly
                        audioStream = CreateAudioSampleProvider(avStream, avAudioCodecCtx, index);
                    }
                }
            }

            // free codec context if failed
            if (!audioStream && avAudioCodecCtx)
            {
                avcodec_free_context(&avAudioCodecCtx);
            }
        }
        else
        {
            DebugMessage(L"Could not find decoder\n");
        }

        return audioStream;
    }


    std::shared_ptr<MediaSampleProvider> FFmpegMediaSource::CreateVideoStream(AVStream* avStream, int index)
    {
        HRESULT hr = S_OK;
        std::shared_ptr<MediaSampleProvider> result = nullptr;

        // Find the video stream and its decoder
        auto avVideoCodec = avcodec_find_decoder(avStream->codecpar->codec_id);

        if (avVideoCodec)
        {
            auto tryAv1hw = avVideoCodec->id == AVCodecID::AV_CODEC_ID_AV1 && std::string(avVideoCodec->name) != "av1" && config->Video().VideoDecoderMode() == VideoDecoderMode::Automatic;
            auto libdav1d = tryAv1hw ? avVideoCodec : NULL;
            if (tryAv1hw)
            {
                avVideoCodec = avcodec_find_decoder_by_name("av1");
                if (!avVideoCodec)
                {
                    avVideoCodec = libdav1d;
                }
            }

            // allocate a new decoding context
            auto avVideoCodecCtx = avcodec_alloc_context3(avVideoCodec);
            if (!avVideoCodecCtx)
            {
                DebugMessage(L"Could not allocate a decoding context\n");
                hr = E_OUTOFMEMORY;
            }

            // create and assign HW device context, if supported and requested
            if (SUCCEEDED(hr) && config->Video().VideoDecoderMode() == VideoDecoderMode::Automatic)
            {
                const AVCodecHWConfig* d3d12Config = nullptr;
                const AVCodecHWConfig* d3d11Config = nullptr;
                int i = 0;
                while (true)
                {
                    auto hwConfig = avcodec_get_hw_config(avVideoCodec, i++);
                    if (!hwConfig)
                    {
                        break;
                    }

                    if (!(hwConfig->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
                    {
                        continue;
                    }

                    if (hwConfig->pix_fmt == AV_PIX_FMT_D3D12 && hwConfig->device_type == AV_HWDEVICE_TYPE_D3D12VA && !d3d12Config && !config->Video().ForceDirectX11Decoder())
                    {
                        d3d12Config = hwConfig;
                    }
                    else if (hwConfig->pix_fmt == AV_PIX_FMT_D3D11 && hwConfig->device_type == AV_HWDEVICE_TYPE_D3D11VA && !d3d11Config)
                    {
                        d3d11Config = hwConfig;
                    }
                }

                auto selectedHwConfig = d3d12Config ? d3d12Config : d3d11Config;
                if (selectedHwConfig)
                {
                    auto hwDeviceType = selectedHwConfig->device_type;
                    auto& hardwareContext = hwDeviceType == AV_HWDEVICE_TYPE_D3D12VA ? avHardwareContextD3D12 : avHardwareContextD3D11;
                    AVBufferRef* hwContext = NULL;
                    if (!hardwareContext)
                    {
                        hardwareContext = av_hwdevice_ctx_alloc(hwDeviceType);
                    }

                    if (!hardwareContext)
                    {
                        hr = E_FAIL;
                    }

                    if (SUCCEEDED(hr) && hwDeviceType == AV_HWDEVICE_TYPE_D3D12VA && !avHardwareContextD3D11)
                    {
                        avHardwareContextD3D11 = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
                        if (!avHardwareContextD3D11)
                        {
                            hr = E_FAIL;
                        }
                    }

                    if (SUCCEEDED(hr) &&
                        (avVideoCodecCtx->codec_id == AV_CODEC_ID_VC1 || avVideoCodecCtx->codec_id == AV_CODEC_ID_WMV3))
                    {
                        // workaround for VC1 and WMV3: use default device context, later replace with actual MSS device context
                        auto& defaultHardwareContext = hwDeviceType == AV_HWDEVICE_TYPE_D3D12VA ? avHardwareContextDefaultD3D12 : avHardwareContextDefaultD3D11;
                        if (!defaultHardwareContext)
                        {
                            hr = av_hwdevice_ctx_create(&defaultHardwareContext, hwDeviceType, NULL, NULL, 0);
                            if (SUCCEEDED(hr))
                            {
                                hr = av_hwdevice_ctx_init(defaultHardwareContext);
                            }

                            if (FAILED(hr) && defaultHardwareContext)
                            {
                                av_buffer_unref(&defaultHardwareContext);
                            }
                        }

                        if (SUCCEEDED(hr))
                        {
                            hwContext = defaultHardwareContext;
                        }
                    }
                    else if (SUCCEEDED(hr))
                    {
                        hwContext = hardwareContext;
                    }

                    if (SUCCEEDED(hr) && hwContext)
                    {
                        avVideoCodecCtx->hw_device_ctx = av_buffer_ref(hwContext);
                    }
                    else if (SUCCEEDED(hr))
                    {
                        hr = E_OUTOFMEMORY;
                    }
                }
            }

            if (SUCCEEDED(hr))
            {
                avVideoCodecCtx->get_format = &FFmpegUtils::get_format;

                // initialize the stream parameters with demuxer information
                hr = avcodec_parameters_to_context(avVideoCodecCtx, avStream->codecpar);
            }

            if (SUCCEEDED(hr))
            {
                // enable multi threading only for SW decoders
                if (!avVideoCodecCtx->hw_device_ctx)
                {
                    unsigned threads = std::thread::hardware_concurrency();
                    avVideoCodecCtx->thread_count = config->Video().MaxDecoderThreads() == 0 ? threads : min((int)threads, config->Video().MaxDecoderThreads());
                    avVideoCodecCtx->thread_type = config->IsFrameGrabber ? FF_THREAD_SLICE : FF_THREAD_FRAME | FF_THREAD_SLICE;
                }

                hr = avcodec_open2(avVideoCodecCtx, avVideoCodec, NULL);
            }

            if (SUCCEEDED(hr))
            {
                // Detect video format and create video stream descriptor accordingly
                result = CreateVideoSampleProvider(avStream, avVideoCodecCtx, index);
            }

            // free codec context if failed
            if (!result && avVideoCodecCtx)
            {
                avcodec_free_context(&avVideoCodecCtx);
            }
        }

        return result;
    }



    void FFmpegMediaSource::SetSubtitleDelay(TimeSpan const& delay)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        try
        {
            for (auto& subtitleStream : subtitleStreamProviders)
            {
                subtitleStream->SetStreamDelay(delay);
            }
        }
        catch (...)
        {
        }
    }

    void FFmpegMediaSource::SetFFmpegAudioFilters(hstring const& audioFilters)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            OutputDebugString(L"\n SetFFmpegAudioFilters failed");
            return;
        }
        for (auto audioStream : audioStreams)
        {
            audioStream->SetFFmpegFilters(audioFilters);
        }
    }

    void FFmpegMediaSource::SetFFmpegAudioFilters(hstring const& audioFilters, winrt::FFmpegInteropX::AudioStreamInfo const& audioStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }
        for (auto internalAudioStream : audioStreams)
        {
            if (internalAudioStream->AudioInfo() == audioStream)
            {
                internalAudioStream->SetFFmpegFilters(audioFilters);
                break;
            }
        }
    }

    void FFmpegMediaSource::SetFFmpegVideoFilters(hstring const& videoFilters)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        for (auto videoStream : videoStreams)
        {
            videoStream->SetFFmpegFilters(videoFilters);
        }
    }

    void FFmpegMediaSource::SetFFmpegVideoFilters(hstring const& videoFilters, winrt::FFmpegInteropX::VideoStreamInfo const& videoStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        for (auto internalvideoStream : videoStreams)
        {
            if (internalvideoStream->VideoInfo() == videoStream)
            {
                internalvideoStream->SetFFmpegFilters(videoFilters);
                break;
            }
        }
    }

    void FFmpegMediaSource::ClearFFmpegAudioFilters()
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }
        for (auto audioStream : audioStreams)
        {
            audioStream->ClearFFmpegFilters();
        }
    }

    void FFmpegMediaSource::ClearFFmpegAudioFilters(winrt::FFmpegInteropX::AudioStreamInfo const& audioStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        for (auto internaAudioStream : audioStreams)
        {
            if (internaAudioStream->AudioInfo() == audioStream)
            {
                internaAudioStream->ClearFFmpegFilters();
                break;
            }
        }
    }

    void FFmpegMediaSource::ClearFFmpegVideoFilters()
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }
        for (auto videoStream : videoStreams)
        {
            videoStream->ClearFFmpegFilters();
        }
    }

    void FFmpegMediaSource::ClearFFmpegVideoFilters(winrt::FFmpegInteropX::VideoStreamInfo const& videoStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        for (auto internaVideoStream : videoStreams)
        {
            if (internaVideoStream->VideoInfo() == videoStream)
            {
                internaVideoStream->ClearFFmpegFilters();
                break;
            }
        }
    }

    hstring FFmpegMediaSource::GetFFmpegAudioFilters(winrt::FFmpegInteropX::AudioStreamInfo const& audioStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return hstring{};
        }

        for (int i = 0; i < audioStreams.size(); i++)
        {
            if (audioStreams.at(i)->AudioInfo() == audioStream)
            {
                return audioStreams.at(i)->GetFFmpegFilters();
            }
        }
        return hstring{};
    }

    hstring FFmpegMediaSource::GetFFmpegVideoFilters(winrt::FFmpegInteropX::VideoStreamInfo const& videoStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return hstring{};
        }
        for (int i = 0; i < videoStreams.size(); i++)
        {
            if (videoStreams.at(i)->VideoInfo() == videoStream)
            {
                return videoStreams.at(i)->GetFFmpegFilters();
            }
        }

        return hstring{};
    }

    ///<summary>Sends a command to audio filters on all enabled audio streams.</summary>
    ///<returns>The result from the filter command. If multiple audio streams are enabled, the result from the first stream that returns a non-error result will be returned.</returns>
    FFmpegInteropX::FilterCommandResult FFmpegMediaSource::SendFFmpegAudioFilterCommand(winrt::hstring target, winrt::hstring command, winrt::hstring arguments)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return FFmpegInteropX::FilterCommandResult(false, L"Closed");
        }
        bool hasResult = false;
        auto result = FFmpegInteropX::FilterCommandResult(false, audioStreams.size() > 0 ? L"No enabled streams" : L"No streams");
        for (int i = 0; i < audioStreams.size(); i++)
        {
            if (audioStreams.at(i)->IsEnabled())
            {
                auto res = audioStreams.at(i)->SendFFmpegFilterCommand(target, command, arguments);
                if (!hasResult || (res.Succeeded() && !result.Succeeded()))
                {
                    result = res;
                    hasResult = true;
                }
            }
        }
        return result;
    }

    ///<summary>Sends a command to audio filters on the specified audio stream.</summary>
    ///<returns>The result from the filter command.</returns>
    FFmpegInteropX::FilterCommandResult FFmpegMediaSource::SendFFmpegAudioFilterCommand(winrt::hstring target, winrt::hstring command, winrt::hstring arguments, winrt::FFmpegInteropX::AudioStreamInfo const& audioStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return FFmpegInteropX::FilterCommandResult(false, L"Closed");
        }
        for (int i = 0; i < audioStreams.size(); i++)
        {
            if (audioStreams.at(i)->AudioInfo() == audioStream)
            {
                if (audioStreams.at(i)->IsEnabled())
                {
                    return audioStreams.at(i)->SendFFmpegFilterCommand(target, command, arguments);
                }
                else
                {
                    return FFmpegInteropX::FilterCommandResult(false, L"Stream disabled");
                }
            }
        }
        return FFmpegInteropX::FilterCommandResult(false, L"Stream not found");
    }

    ///<summary>Sends a command to video filters on all enabled video streams.</summary>
    ///<returns>The result from the filter command. If multiple video streams are enabled, the result from the first stream that returns a non-error result will be returned.</returns>
    FFmpegInteropX::FilterCommandResult FFmpegMediaSource::SendFFmpegVideoFilterCommand(winrt::hstring target, winrt::hstring command, winrt::hstring arguments)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return FFmpegInteropX::FilterCommandResult(false, L"Closed");
        }
        bool hasResult = false;
        auto result = FFmpegInteropX::FilterCommandResult(false, videoStreams.size() > 0 ? L"No enabled streams" : L"No streams");
        for (int i = 0; i < videoStreams.size(); i++)
        {
            if (videoStreams.at(i)->IsEnabled())
            {
                auto res = videoStreams.at(i)->SendFFmpegFilterCommand(target, command, arguments);
                if (!hasResult || (res.Succeeded() && !result.Succeeded()))
                {
                    result = res;
                    hasResult = true;
                }
            }
        }
        return result;
    }

    ///<summary>Sends a command to video filters on the specified video stream.</summary>
    ///<returns>The result from the filter command.</returns>
    FFmpegInteropX::FilterCommandResult FFmpegMediaSource::SendFFmpegVideoFilterCommand(winrt::hstring target, winrt::hstring command, winrt::hstring arguments, winrt::FFmpegInteropX::VideoStreamInfo const& videoStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return FFmpegInteropX::FilterCommandResult(false, L"Closed");
        }
        for (int i = 0; i < videoStreams.size(); i++)
        {
            if (videoStreams.at(i)->VideoInfo() == videoStream)
            {
                if (videoStreams.at(i)->IsEnabled())
                {
                    return videoStreams.at(i)->SendFFmpegFilterCommand(target, command, arguments);
                }
                else
                {
                    return FFmpegInteropX::FilterCommandResult(false, L"Stream disabled");
                }
            }
        }
        return FFmpegInteropX::FilterCommandResult(false, L"Stream not found");
    }


    FFmpegInteropX::MediaThumbnailData FFmpegMediaSource::ExtractThumbnail()
    {
        std::lock_guard lock(mutex);
        return thumbnailData;
    }

    FFmpegInteropX::MediaThumbnailData FFmpegMediaSource::ExtractThumbnail(AVStream* imageStream)
    {
        if (isClosed || !imageStream->attached_pic.data || !imageStream->attached_pic.buf || !imageStream->attached_pic.size)
        {
            return nullptr;
        }

        hstring extension = L".jpg";
        switch (imageStream->codecpar->codec_id)
        {
        case AV_CODEC_ID_MJPEG:
        case AV_CODEC_ID_MJPEGB:
        case AV_CODEC_ID_JPEG2000:
        case AV_CODEC_ID_JPEGLS: extension = L".jpg"; break;
        case AV_CODEC_ID_PNG: extension = L".png"; break;
        case AV_CODEC_ID_BMP: extension = L".bmp"; break;
        }

        auto bufferRef = av_buffer_ref(imageStream->attached_pic.buf);
        if (bufferRef)
        {
            auto buffer = NativeBuffer::NativeBufferFactory::CreateNativeBuffer(bufferRef->data, (UINT32)imageStream->attached_pic.size, free_buffer, bufferRef);
            return MediaThumbnailData(buffer, extension);
        }

        return nullptr;
    }

    Windows::Media::Core::MediaStreamSource FFmpegMediaSource::GetMediaStreamSource()
    {
        std::lock_guard lock(mutex);
        if (this->config->IsFrameGrabber) throw_hresult(E_UNEXPECTED);
        return mssWeak.get();
    }

    MediaSource FFmpegMediaSource::CreateMediaSource()
    {
        for (auto& stream : sampleProviders)
        {
            if (stream)
            {
                stream->NotifyCreateSource();
            }
        }

        if (this->config->IsFrameGrabber) throw_hresult(E_UNEXPECTED);

        auto mss = CreateMediaStreamSource();

        MediaSource source = MediaSource::CreateFromMediaStreamSource(mss);
        for (auto& stream : subtitleStreamProviders)
        {
            source.ExternalTimedMetadataTracks().Append(stream->SubtitleTrack);
        }
        for (auto subtitleInfo : SubtitleStreams())
        {
            if (subtitleInfo.IsExternal()) {
                source.ExternalTimedMetadataTracks().Append(subtitleInfo.SubtitleTrack());
            }
        }

        if (chapterInfos.Size() > 0)
        {
            auto track = TimedMetadataTrack(L"Chapters", L"", TimedMetadataKind::Chapter);
            for (auto chapter : chapterInfos)
            {
                auto cue = ChapterCue();
                cue.Title(chapter.Title());
                cue.StartTime(chapter.StartTime());
                cue.Duration(chapter.Duration());
                track.AddCue(cue);
            }
            source.ExternalTimedMetadataTracks().Append(track);
        }

        return source;
    }

    MediaPlaybackItem FFmpegMediaSource::CreateMediaPlaybackItem()
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            throw_hresult(RO_E_CLOSED);
        }

        if (this->config->IsFrameGrabber || playbackItemWeak.get() != nullptr) throw_hresult(E_UNEXPECTED);
        auto playbackItem = MediaPlaybackItem(CreateMediaSource());
        InitializePlaybackItem(playbackItem);
        return playbackItem;
    }

    MediaPlaybackItem FFmpegMediaSource::CreateMediaPlaybackItem(TimeSpan const& startTime)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            throw_hresult(RO_E_CLOSED);
        }

        if (this->config->IsFrameGrabber || playbackItemWeak.get() != nullptr) throw_hresult(E_UNEXPECTED);
        auto playbackItem = MediaPlaybackItem(CreateMediaSource(), startTime);
        InitializePlaybackItem(playbackItem);
        return playbackItem;
    }

    MediaPlaybackItem FFmpegMediaSource::CreateMediaPlaybackItem(TimeSpan const& startTime, TimeSpan const& durationLimit)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            throw_hresult(RO_E_CLOSED);
        }

        if (this->config->IsFrameGrabber || playbackItemWeak.get() != nullptr) throw_hresult(E_UNEXPECTED);
        auto playbackItem = MediaPlaybackItem(CreateMediaSource(), startTime, durationLimit);
        InitializePlaybackItem(playbackItem);
        return playbackItem;
    }

    IAsyncAction FFmpegMediaSource::OpenWithMediaPlayerAsync(MediaPlayer mediaPlayer)
    {
        auto playbackItem = playbackItemWeak.get();
        if (!playbackItem)
        {
            playbackItem = CreateMediaPlaybackItem();
        }

        // Does not seem to work on Windows 10?!
        //auto mediaSource = playbackItem.Source();
        //if (!mediaSource.IsOpen())
        //{
        //    co_await mediaSource.OpenAsync();
        //}

        task_completion_event<bool> tce;

        auto openedToken = mediaPlayer.MediaOpened([tce](MediaPlayer const&, IInspectable const&) { tce.set(true); });
        auto failedToken = mediaPlayer.MediaFailed([tce](MediaPlayer const&, MediaPlayerFailedEventArgs const&) { tce.set(false); });

        mediaPlayer.Source(playbackItem);
        auto currentPlaybackItemWeak = this->playbackItemWeak;

        auto result = co_await task<bool>(tce);

        mediaPlayer.MediaOpened(openedToken);
        mediaPlayer.MediaFailed(failedToken);

        auto source = mediaPlayer.Source();
        if (!result || source != playbackItem)
        {
            // we were disposed already
            playbackItem.Source().Close();
        }
        else
        {
            // register for soruce changed event
            auto tokenPtr = new event_token[1]();
            tokenPtr[0] = mediaPlayer.SourceChanged([tokenPtr, currentPlaybackItemWeak](MediaPlayer const& mediaPlayer, IInspectable const&)
                {
                    auto playbackItem = currentPlaybackItemWeak.get();
                    if (!playbackItem)
                    {
                        // we were disposed already
                        mediaPlayer.SourceChanged(tokenPtr[0]);
                        delete[] tokenPtr;
                    }
                    else
                    {
                        auto source = mediaPlayer.Source();
                        if (source != playbackItem)
                        {
                            // source has changed. close now.
                            playbackItem.Source().Close();
                            mediaPlayer.SourceChanged(tokenPtr[0]);
                            delete[] tokenPtr;
                        }
                    }
                });
        }
    }

    IAsyncOperation<winrt::FFmpegInteropX::FFmpegMediaSource> FFmpegMediaSource::ReadExternalSubtitleStreamAsync(IRandomAccessStream stream,
        hstring streamName,
        winrt::FFmpegInteropX::MediaSourceConfig const& config,
        VideoStreamDescriptor videoDescriptor,
        uint64_t windowId,
        bool useHdr)
    {
        winrt::apartment_context caller; // Capture calling context.
        co_await winrt::resume_background();

        auto cancellation = co_await get_cancellation_token();
        auto subConfig(winrt::make_self<MediaSourceConfig>());
        subConfig->IsExternalSubtitleParser = true;
        subConfig->Subtitles().DefaultStreamName(streamName);
        subConfig->Subtitles().DefaultSubtitleDelay(config.Subtitles().DefaultSubtitleDelay());
        subConfig->Subtitles().ExternalSubtitleEncoding(config.Subtitles().ExternalSubtitleEncoding());
        subConfig->Subtitles().ExternalSubtitleAnsiEncoding(config.Subtitles().ExternalSubtitleAnsiEncoding());
        subConfig->Subtitles().OverrideSubtitleStyles(config.Subtitles().OverrideSubtitleStyles());
        subConfig->Subtitles().SubtitleRegion(config.Subtitles().SubtitleRegion());
        subConfig->Subtitles().SubtitleStyle(config.Subtitles().SubtitleStyle());
        subConfig->Subtitles().AutoSelectForcedSubtitles(false);
        subConfig->Subtitles().MinimumSubtitleDuration(config.Subtitles().MinimumSubtitleDuration());
        subConfig->Subtitles().AdditionalSubtitleDuration(config.Subtitles().AdditionalSubtitleDuration());
        subConfig->Subtitles().PreventModifiedSubtitleDurationOverlap(config.Subtitles().PreventModifiedSubtitleDurationOverlap());

        if (videoDescriptor)
        {
            subConfig->AdditionalFFmpegSubtitleOptions = PropertySet();

            subConfig->AdditionalFFmpegSubtitleOptions.Insert(L"subfps",
                winrt::box_value(winrt::to_hstring(videoDescriptor.EncodingProperties().FrameRate().Numerator()) + L"/" + winrt::to_hstring(videoDescriptor.EncodingProperties().FrameRate().Denominator())));
        }
        auto externalSubsParser = FFmpegMediaSource::CreateFromStream(stream, subConfig, windowId, useHdr);

        if (externalSubsParser->SubtitleStreams().Size() > 0)
        {
            if (videoDescriptor)
            {
                auto encodingProperties = videoDescriptor.EncodingProperties();
                auto pixelAspect = (double)encodingProperties.PixelAspectRatio().Numerator() / encodingProperties.PixelAspectRatio().Denominator();
                auto videoAspect = ((double)encodingProperties.Width() / encodingProperties.Height()) / pixelAspect;
                for (auto& subtitleStream : externalSubsParser->subtitleStreamProviders)
                {
                    subtitleStream->NotifyVideoFrameSize(encodingProperties.Width(), encodingProperties.Height(), videoAspect);
                }
            }

            int readResult = 0;
            while ((readResult = externalSubsParser->m_pReader->ReadPacket()) >= 0)
            {
                //Concurrency::interruption_point();
                if (cancellation()) co_return nullptr;
            }
        }

        co_await caller;
        co_return externalSubsParser.as<winrt::FFmpegInteropX::FFmpegMediaSource>();
    }

    IAsyncOperation<Collections::IVectorView<FFmpegInteropX::SubtitleStreamInfo>> FFmpegMediaSource::AddExternalSubtitleAsync(IRandomAccessStream stream, hstring streamName)
    {
        auto strong = get_strong();

        winrt::apartment_context caller; // Capture calling context.
        co_await winrt::resume_background();
        auto videoDescriptor = currentVideoStream ? (currentVideoStream->StreamDescriptor()).as<VideoStreamDescriptor>() : nullptr;

        auto externalSubsParser = (co_await ReadExternalSubtitleStreamAsync(stream, streamName, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), videoDescriptor, windowId, useHdr)).as<winrt::FFmpegInteropX::implementation::FFmpegMediaSource>();

        Collections::IVectorView<FFmpegInteropX::SubtitleStreamInfo> result;
        {
            std::lock_guard lock(mutex);
            if (isClosed)
            {
                throw_hresult(RO_E_CLOSED);
            }
            if (config->Subtitles().DefaultSubtitleDelay().count() != externalSubsParser->config->Subtitles().DefaultSubtitleDelay().count())
            {
                //this should never happen?
                externalSubsParser->SetSubtitleDelay(config->Subtitles().DefaultSubtitleDelay());
            }

            int subtitleTracksCount = 0;

            for (auto& externalSubtitle : externalSubsParser->subtitleStreamProviders)
            {
                if (externalSubtitle->SubtitleTrack.Cues().Size() > 0)
                {
                    // detach stream
                    externalSubtitle->Detach();

                    // find and add stream info

                    subtitleStrInfos.Append(externalSubtitle->SubtitleInfo());
                    // add stream
                    if (!isClosed)
                    {
                        subtitleStreamProviders.push_back(externalSubtitle);
                    }
                    if (auto playbackItem = playbackItemWeak.get())
                    {
                        playbackItem.Source().ExternalTimedMetadataTracks().Append(externalSubtitle->SubtitleTrack);
                    }
                    subtitleTracksCount++;
                }
            }

            if (subtitleTracksCount == 0)
            {
                throw_hresult(E_INVALIDARG);
            }

            subtitleStreamInfos = subtitleStrInfos.GetView();
            result = externalSubsParser->SubtitleStreams();
        }

        co_await caller;
        co_return result;
    }

    IAsyncOperation<Collections::IVectorView<FFmpegInteropX::SubtitleStreamInfo>> FFmpegMediaSource::AddExternalSubtitleAsync(IRandomAccessStream stream)
    {
        return AddExternalSubtitleAsync(stream, config->Subtitles().DefaultExternalSubtitleStreamName());
    }

    void FFmpegMediaSource::StartBuffering()
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        m_pReader->Start();
    }

    FFmpegInteropX::MediaSourceConfig FFmpegMediaSource::Configuration()
    {
        return config.as<winrt::FFmpegInteropX::MediaSourceConfig>();
    }

    Collections::IMapView<hstring, Collections::IVectorView<hstring>> FFmpegMediaSource::MetadataTags()
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return metadata->MetadataTags();
        }

        metadata->LoadMetadataTags(avFormatCtx);
        return metadata->MetadataTags();
    }

    TimeSpan FFmpegMediaSource::Duration()
    {
        return mediaDuration;
    }

    FFmpegInteropX::VideoStreamInfo FFmpegMediaSource::CurrentVideoStream()
    {
        std::lock_guard lock(mutex);
        return currentVideoStreamInfo;
    }

    FFmpegInteropX::AudioStreamInfo FFmpegMediaSource::CurrentAudioStream()
    {
        std::lock_guard lock(mutex);
        return currentAudioStreamInfo;
    }

    Collections::IVectorView<FFmpegInteropX::VideoStreamInfo> FFmpegMediaSource::VideoStreams()
    {
        return videoStreamInfos;
    }

    Collections::IVectorView<FFmpegInteropX::AudioStreamInfo> FFmpegMediaSource::AudioStreams()
    {
        return audioStreamInfos;
    }

    Collections::IVectorView<FFmpegInteropX::SubtitleStreamInfo> FFmpegMediaSource::SubtitleStreams()
    {
        return subtitleStreamInfos;
    }

    Collections::IVectorView<FFmpegInteropX::ChapterInfo> FFmpegMediaSource::ChapterInfos()
    {
        return chapterInfos;
    }

    FFmpegInteropX::FormatInfo FFmpegMediaSource::FormatInfo()
    {
        return formatInfo;
    }

    bool FFmpegMediaSource::HasThumbnail()
    {
        return thumbnailData != nullptr;
    }

    MediaPlaybackItem FFmpegMediaSource::PlaybackItem()
    {
        return playbackItemWeak.get();
    }

    void FFmpegMediaSource::SetStreamDelay(FFmpegInteropX::IStreamInfo const& stream, TimeSpan const& delay)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }
        for (auto provider : sampleProviders)
        {
            if (provider->StreamInfo() == stream)
            {
                provider->SetStreamDelay(delay);
                return;
            }
        }
    }

    TimeSpan FFmpegMediaSource::GetStreamDelay(FFmpegInteropX::IStreamInfo const& stream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return TimeSpan{ 0L };
        }
        for (auto provider : sampleProviders)
        {
            if (provider->StreamInfo() == stream)
            {
                return provider->GetStreamDelay();
            }
        }

        return TimeSpan{ 0L };
    }

    MediaPlaybackSession FFmpegMediaSource::PlaybackSession()
    {
        return sessionWeak.get();
    }

    void FFmpegMediaSource::PlaybackSession(MediaPlaybackSession const& value)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        if (auto strong = sessionWeak.get())
        {
            strong.PositionChanged(sessionPositionEvent);
        }
        sessionWeak = value;
        if (value)
        {
            sessionPositionEvent = value.PositionChanged({ get_weak(), &FFmpegInteropX::implementation::FFmpegMediaSource::OnPositionChanged });
        }
    }

    void FFmpegMediaSource::Close()
    {
        Close(false);
    }

    void FFmpegMediaSource::Close(bool onMediaSourceClosed)
    {
        isShuttingDown = true;
        std::lock_guard lock(mutex);

        if (onMediaSourceClosed)
        {
            if (config->General().KeepMetadataOnMediaSourceClosed())
            {
                // Save metadata before closing
                if (avFormatCtx)
                {
                    metadata->LoadMetadataTags(avFormatCtx);
                }
            }
            else
            {
                metadata->Clear();
                thumbnailData = nullptr;
            }
        }

        if (auto mss = mssWeak.get())
        {
            mss.Starting(startingRequestedToken);
            mss.SampleRequested(sampleRequestedToken);
            mss.SwitchStreamsRequested(switchStreamRequestedToken);
            mss.Closed(closeToken);
            mssWeak = nullptr;
        }

        if (auto playbackItem = playbackItemWeak.get())
        {
            playbackItem.AudioTracksChanged(audioTracksChangedToken);
            playbackItem.TimedMetadataTracks().PresentationModeChanged(subtitlePresentationModeChangedToken);
            playbackItemWeak = nullptr;
        }

        PlaybackSession(nullptr);

        // Clear our data
        currentAudioStream = nullptr;
        currentVideoStream = nullptr;

        if (m_pReader != nullptr)
        {
            m_pReader->Stop();
            m_pReader->Flush();
            m_pReader = nullptr;
        }

        subtitleStreamProviders.clear();
        sampleProviders.clear();
        audioStreams.clear();
        videoStreams.clear();

        if (avFormatCtx)
        {
            avformat_close_input(&avFormatCtx);
        }

        if (avIOCtx)
        {
            avIOCtx->opaque = NULL;
            avio_closep(&avIOCtx);
        }

        if (avDict)
        {
            av_dict_free(&avDict);
        }

        if (avHardwareContextD3D11)
        {
            av_buffer_unref(&avHardwareContextD3D11);
        }
        if (avHardwareContextD3D12)
        {
            av_buffer_unref(&avHardwareContextD3D12);
        }
        if (avHardwareContextDefaultD3D11)
        {
            av_buffer_unref(&avHardwareContextDefaultD3D11);
        }
        if (avHardwareContextDefaultD3D12)
        {
            av_buffer_unref(&avHardwareContextDefaultD3D12);
        }

        if (deviceHandle && deviceManager)
        {
            deviceManager->CloseDeviceHandle(deviceHandle);
        }

        deviceManager = nullptr;

        isClosed = true;
    }


    std::shared_ptr<MediaSampleProvider> FFmpegMediaSource::CreateAudioSampleProvider(AVStream* avStream, AVCodecContext* avAudioCodecCtx, int index)
    {
        UNREFERENCED_PARAMETER(avStream);
        std::shared_ptr<MediaSampleProvider> audioSampleProvider = nullptr;
        if (avAudioCodecCtx->codec_id == AV_CODEC_ID_AAC && config->Audio().SystemDecoderAAC())
        {
            AudioEncodingProperties encodingProperties;
            if (avAudioCodecCtx->extradata_size == 0)
            {
                encodingProperties = AudioEncodingProperties::CreateAacAdts(avAudioCodecCtx->sample_rate, avAudioCodecCtx->ch_layout.nb_channels, (unsigned int)avAudioCodecCtx->bit_rate);
            }
            else
            {
                encodingProperties = AudioEncodingProperties::CreateAac(avAudioCodecCtx->profile == AV_PROFILE_AAC_HE || avAudioCodecCtx->profile == AV_PROFILE_AAC_HE_V2 ? avAudioCodecCtx->sample_rate / 2 : avAudioCodecCtx->sample_rate, avAudioCodecCtx->ch_layout.nb_channels, (unsigned int)avAudioCodecCtx->bit_rate);
            }
            audioSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, encodingProperties, HardwareDecoderStatus::Unknown));
        }
        else if (avAudioCodecCtx->codec_id == AV_CODEC_ID_MP3 && config->Audio().SystemDecoderMP3())
        {
            AudioEncodingProperties encodingProperties = AudioEncodingProperties::CreateMp3(avAudioCodecCtx->sample_rate, avAudioCodecCtx->ch_layout.nb_channels, (unsigned int)avAudioCodecCtx->bit_rate);
            audioSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, encodingProperties, HardwareDecoderStatus::Unknown));
        }
        else
        {
            audioSampleProvider = std::shared_ptr<MediaSampleProvider>(new UncompressedAudioSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index));
        }

        auto hr = audioSampleProvider->Initialize();
        if (FAILED(hr))
        {
            audioSampleProvider = nullptr;
        }

        return audioSampleProvider;
    }

    bool FFmpegMediaSource::CheckUseHardwareAcceleration(AVCodecContext* avCodecCtx, HardwareAccelerationStatus const& status, HardwareDecoderStatus& hardwareDecoderStatus, int maxProfile, int maxLevel)
    {
        UNREFERENCED_PARAMETER(maxProfile);
        bool result = false;
        if (!config->IsFrameGrabber)
        {
#pragma warning (disable: 4973)

            if (config->Video().VideoDecoderMode() == VideoDecoderMode::AutomaticSystemDecoder)
            {
                result = CodecChecker::CheckUseHardwareAcceleration(status,
                    avCodecCtx->codec_id, avCodecCtx->profile, avCodecCtx->width, avCodecCtx->height);

                // check level, if restricted
                if (result && maxLevel >= 0)
                {
                    result = avCodecCtx->level <= maxLevel;
                }

                hardwareDecoderStatus = result ? HardwareDecoderStatus::Available : HardwareDecoderStatus::NotAvailable;
            }
            else if (config->Video().VideoDecoderMode() == VideoDecoderMode::ForceSystemDecoder)
            {
                result = true;
            }
            else
            {
                result = false;
            }
#pragma warning (default: 4973)

        }

        return result;
    }

    void FFmpegMediaSource::CheckUseHdr(winrt::com_ptr<MediaSourceConfig> const& config, bool checkDisplayInformation, bool& useHdr, uint64_t& windowId)
    {
        switch (config->Video().HdrSupport())
        {
        case HdrSupport::Enabled:
            useHdr = true;
            break;
        case HdrSupport::Automatic:

            if (checkDisplayInformation)
            {
                try
                {
#ifdef Win32
                    if (PlatformInfo::IsWinUI())
                    {
                        useHdr = Win32CheckHdr(windowId);
                    }
                    else
                    {
                        useHdr = UwpCheckUseHdr(windowId);
                    }
#else // UWP
                    useHdr = UwpCheckUseHdr(windowId);
#endif // Win32
                }
                catch (...)
                {
                }
            }
            break;
        default:
            break;
        }
    }

#ifdef Win32

    bool FFmpegMediaSource::Win32CheckHdr(uint64_t& windowId)
    {
        if (windowId)
        {
            Microsoft::UI::WindowId id{ windowId };
            auto displayInfo = Microsoft::Graphics::Display::DisplayInformation::CreateForWindowId(id);
            if (displayInfo)
            {
                auto colorInfo = displayInfo.GetAdvancedColorInfo();
                if (colorInfo.CurrentAdvancedColorKind() == Microsoft::Graphics::Display::DisplayAdvancedColorKind::HighDynamicRange)
                {
                    return true;
                }
            }
        }

        return false;
    }

#endif //Win32


    bool FFmpegMediaSource::UwpCheckUseHdr(uint64_t& windowId)
    {
        UNREFERENCED_PARAMETER(windowId);

        if (PlatformInfo::IsXbox())
        {
            // HdmiDisplayInformation is xbox only, DisplayInformation is non-xbox only, each being null in the other case
            auto hdmiDisplayInfo = Windows::Graphics::Display::Core::HdmiDisplayInformation::GetForCurrentView();
            if (hdmiDisplayInfo)
            {
                auto currentDisplayMode = hdmiDisplayInfo.GetCurrentDisplayMode();
                if (currentDisplayMode && currentDisplayMode.ColorSpace() == Windows::Graphics::Display::Core::HdmiDisplayColorSpace::BT2020)
                {
                    return true;
                }
            }
        }
        else
        {
            auto displayInfo = Windows::Graphics::Display::DisplayInformation::GetForCurrentView();
            if (displayInfo)
            {
                auto colorInfo = displayInfo.GetAdvancedColorInfo();
                if (colorInfo.CurrentAdvancedColorKind() == Windows::Graphics::Display::AdvancedColorKind::HighDynamicRange)
                {
                    return true;
                }
            }
        }

        return false;
    }

    std::shared_ptr<MediaSampleProvider> FFmpegMediaSource::CreateVideoSampleProvider(AVStream* avStream, AVCodecContext* avVideoCodecCtx, int index)
    {
        UNREFERENCED_PARAMETER(avStream);

        std::shared_ptr<MediaSampleProvider> videoSampleProvider = nullptr;
        winrt::FFmpegInteropX::HardwareDecoderStatus hardwareDecoderStatus = HardwareDecoderStatus::Unknown;

#pragma warning (disable: 4973)

        if (config->Video().VideoDecoderMode() == VideoDecoderMode::AutomaticSystemDecoder)
        {
            CodecChecker::Initialize();
        }

        if (avVideoCodecCtx->codec_id == AV_CODEC_ID_H264 &&
            (CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationH264(), hardwareDecoderStatus, config->Video().SystemDecoderH264MaxProfile(), config->Video().SystemDecoderH264MaxLevel())))
        {
            auto videoProperties = VideoEncodingProperties::CreateH264();

            // Check for H264 bitstream flavor. H.264 AVC extradata starts with 1 while non AVC one starts with 0
            if (avVideoCodecCtx->extradata != nullptr && avVideoCodecCtx->extradata_size > 0 && avVideoCodecCtx->extradata[0] == 1)
            {
                videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new H264AVCSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
            }
            else
            {
                videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new NALPacketSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
            }
        }
        else if (avVideoCodecCtx->codec_id == AV_CODEC_ID_HEVC &&
            CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationHEVC(), hardwareDecoderStatus, config->Video().SystemDecoderHEVCMaxProfile(), config->Video().SystemDecoderHEVCMaxLevel()))
        {
            auto videoProperties = VideoEncodingProperties::CreateHevc();
            // Check for HEVC bitstream flavor.
            if (avVideoCodecCtx->extradata != nullptr && avVideoCodecCtx->extradata_size > 22 &&
                (avVideoCodecCtx->extradata[0] || avVideoCodecCtx->extradata[1] || avVideoCodecCtx->extradata[2] > 1))
            {
                videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new HEVCSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
            }
            else
            {
                videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new NALPacketSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
            }
        }
        else if (avVideoCodecCtx->codec_id == AV_CODEC_ID_WMV3 &&
            CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationWMV3(), hardwareDecoderStatus, -1, -1) &&
            avVideoCodecCtx->extradata_size > 0)
        {
            auto videoProperties = VideoEncodingProperties();
            videoProperties.Subtype(MediaEncodingSubtypes::Wmv3());

            auto extradata = array_view(avVideoCodecCtx->extradata, avVideoCodecCtx->extradata_size);
            videoProperties.SetFormatUserData(extradata);
            videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
        }
        else if (avVideoCodecCtx->codec_id == AV_CODEC_ID_VC1 &&
            CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationVC1(), hardwareDecoderStatus, -1, -1) &&
            avVideoCodecCtx->extradata_size > 0)
        {
            auto videoProperties = VideoEncodingProperties();
            videoProperties.Subtype(MediaEncodingSubtypes::Wvc1());

            auto extradata = array_view(avVideoCodecCtx->extradata, avVideoCodecCtx->extradata_size);
            videoProperties.SetFormatUserData(extradata);
            videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
        }
        else if (avVideoCodecCtx->codec_id == AV_CODEC_ID_MPEG2VIDEO &&
            CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationMPEG2(), hardwareDecoderStatus, -1, -1))
        {
            auto videoProperties = VideoEncodingProperties();
            videoProperties.Subtype(MediaEncodingSubtypes::Mpeg2());

            videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
        }
        else if (avVideoCodecCtx->codec_id == AV_CODEC_ID_VP9 &&
            CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationVP9(), hardwareDecoderStatus, -1, -1))
        {
            auto videoProperties = VideoEncodingProperties();
            videoProperties.Subtype(MediaEncodingSubtypes::Vp9());

            videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
        }
        else if (avVideoCodecCtx->codec_id == AV_CODEC_ID_VP8 &&
            CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationVP8(), hardwareDecoderStatus, -1, -1))

        {
            auto videoProperties = VideoEncodingProperties();
            videoProperties.Subtype(Windows::Media::Core::CodecSubtypes::VideoFormatVP80());

            videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
        }
        else if (avVideoCodecCtx->hw_device_ctx)
        {
            hardwareDecoderStatus = HardwareDecoderStatus::Available;
            if (((AVHWDeviceContext*)avVideoCodecCtx->hw_device_ctx->data)->type == AV_HWDEVICE_TYPE_D3D12VA)
            {
                videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new D3D12VideoSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, hardwareDecoderStatus, useHdr));
            }
            else
            {
                videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new D3D11VideoSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, hardwareDecoderStatus, useHdr));
            }
        }
        else
        {
            if (config->Video().VideoDecoderMode() == VideoDecoderMode::AutomaticSystemDecoder)
            {
                hardwareDecoderStatus = HardwareDecoderStatus::NotAvailable;
            }
            videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new UncompressedVideoSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, hardwareDecoderStatus, useHdr));
        }

#pragma warning (default: 4973)

        auto hr = videoSampleProvider->Initialize();

        if (FAILED(hr))
        {
            videoSampleProvider = nullptr;
        }

        return videoSampleProvider;
    }

    HRESULT FFmpegMediaSource::ParseOptions(PropertySet const& ffmpegOptions)
    {
        HRESULT hr = S_OK;

        // Convert FFmpeg options given in PropertySet to AVDictionary. List of options can be found in https://www.ffmpeg.org/ffmpeg-protocols.html
        if (ffmpegOptions != nullptr)
        {
            auto options = ffmpegOptions.First();

            while (options.HasCurrent())
            {
                auto key = StringUtils::PlatformStringToUtf8String(options.Current().Key());
                hstring value = StringUtils::ToString(options.Current().Value());
                if (!value.empty())
                {
                    // Add key and value pair entry
                    auto valCstr = StringUtils::PlatformStringToUtf8String(value);
                    if (av_dict_set(&avDict, key.c_str(), valCstr.c_str(), 0) < 0)
                    {
                        hr = E_INVALIDARG;
                        break;
                    }
                }
                options.MoveNext();
            }
        }

        return hr;
    }

    void FFmpegMediaSource::MediaStreamSourceClosed(MediaStreamSource const&, MediaStreamSourceClosedEventArgs const&)
    {
        Close(true);
    }

    void FFmpegMediaSource::OnStarting(MediaStreamSource const& sender, MediaStreamSourceStartingEventArgs const& args)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }
        MediaStreamSourceStartingRequest request = args.Request();

        try
        {
            if (isFirstSeek && (avHardwareContextD3D11 || avHardwareContextD3D12))
            {
                HRESULT hr = DirectXInteropHelper::GetDeviceManagerFromStreamSource(sender, deviceManager);
                if (SUCCEEDED(hr) && avHardwareContextD3D11)
                {
                    hr = D3D11VideoSampleProvider::InitializeHardwareDeviceContext(avHardwareContextD3D11, deviceManager, &deviceHandle);
                }
                if (SUCCEEDED(hr) && avHardwareContextD3D12)
                {
                    hr = D3D12VideoSampleProvider::InitializeHardwareDeviceContext(avHardwareContextD3D12, deviceManager);
                }

                if (SUCCEEDED(hr))
                {
                    // assign device and context
                    for (auto& stream : videoStreams)
                    {
                        // set device pointers to stream
                        hr = stream->SetHardwareDevice(avHardwareContextD3D11, avHardwareContextD3D12);

                        if (!SUCCEEDED(hr))
                        {
                            break;
                        }
                    }
                }
                else
                {
                    // unref all hw device contexts
                    for (auto& stream : videoStreams)
                    {
                        stream->FreeHardwareDevice();
                    }
                    av_buffer_unref(&avHardwareContextD3D11);
                    av_buffer_unref(&avHardwareContextD3D12);
                }
            }

            // Perform seek operation when MediaStreamSource received seek event from MediaElement
            if (request.StartPosition() && request.StartPosition().Value().count() <= mediaDuration.count() && (!isFirstSeek || request.StartPosition().Value().count() > 0))
            {
                if (currentVideoStream && !currentVideoStream->IsEnabled())
                {
                    currentVideoStream->EnableStream();
                }

                if (currentAudioStream && !currentAudioStream->IsEnabled())
                {
                    currentAudioStream->EnableStream();
                }

                TimeSpan actualPosition = request.StartPosition().Value();
                auto hr = Seek(request.StartPosition().Value(), actualPosition, true);
                if (SUCCEEDED(hr))
                {
                    request.SetActualStartPosition(actualPosition);
                }
            }
        }
        catch (...)
        {
            DebugMessage(L"Exception in OnStarting()!");
        }

        isFirstSeek = false;
        isFirstSeekAfterStreamSwitch = false;
    }

    void FFmpegMediaSource::OnSampleRequested(winrt::Windows::Media::Core::MediaStreamSource const& sender, winrt::Windows::Media::Core::MediaStreamSourceSampleRequestedEventArgs const& args)
    {
        UNREFERENCED_PARAMETER(sender);
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        try
        {
            if (config->General().ReadAheadBufferEnabled())
            {
                m_pReader->Start();
            }
            if (currentAudioStream && args.Request().StreamDescriptor() == currentAudioStream->StreamDescriptor())
            {
                auto sample = currentAudioStream->GetNextSample();
                CheckExtendDuration(sample);
                args.Request().Sample(sample);
            }
            else if (currentVideoStream && args.Request().StreamDescriptor() == currentVideoStream->StreamDescriptor())
            {
                CheckVideoDeviceChanged(sender);
                auto sample = currentVideoStream->GetNextSample();
                CheckExtendDuration(sample);
                args.Request().Sample(sample);
            }
            else
            {
                args.Request().Sample(nullptr);
            }
        }
        catch (...)
        {
            DebugMessage(L"Exception in OnSampleRequested()!");
        }
    }

    void FFmpegMediaSource::CheckExtendDuration(MediaStreamSample sample)
    {
        if (sample && config->General().AutoExtendDuration())
        {
            auto sampleEnd = sample.Timestamp() + sample.Duration();
            if (TimeSpan::zero() < mediaDuration && (mediaDuration < sampleEnd ||
                (lastDurationExtension && (mediaDuration - sampleEnd).count() < 5000000)))
            {
                auto extension = min(lastDurationExtension + 1, 5);

                mediaDuration += TimeSpan{ extension * 10000000 };
                if (auto mss = mssWeak.get())
                {
                    mss.Duration(mediaDuration);
                }

                lastDurationExtension = extension;
            }
        }
    }

    void FFmpegMediaSource::CheckVideoDeviceChanged(MediaStreamSource const& mss)
    {
        bool hasDeviceChanged = false;
        HRESULT hr = S_OK;
        if (deviceManager)
        {
            hr = deviceManager->TestDevice(deviceHandle);
            hasDeviceChanged = hr == MF_E_DXGI_NEW_VIDEO_DEVICE;
        }

        if (hasDeviceChanged && (avHardwareContextD3D11 || avHardwareContextD3D12))
        {
            hr = S_OK;
            bool recreateD3D11 = avHardwareContextD3D11 != nullptr;
            bool recreateD3D12 = avHardwareContextD3D12 != nullptr;
            av_buffer_unref(&avHardwareContextD3D11);
            av_buffer_unref(&avHardwareContextD3D12);

            if (deviceHandle && deviceManager)
            {
                deviceManager->CloseDeviceHandle(deviceHandle);
                deviceHandle = nullptr;
            }

            if (recreateD3D11)
            {
                avHardwareContextD3D11 = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
                if (!avHardwareContextD3D11)
                {
                    hr = E_OUTOFMEMORY;
                }
            }
            if (SUCCEEDED(hr) && recreateD3D12)
            {
                avHardwareContextD3D12 = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D12VA);
                if (!avHardwareContextD3D12)
                {
                    hr = E_OUTOFMEMORY;
                }
            }

            if (SUCCEEDED(hr) && avHardwareContextD3D11)
            {
                hr = D3D11VideoSampleProvider::InitializeHardwareDeviceContext(avHardwareContextD3D11, deviceManager, &deviceHandle);
            }
            if (SUCCEEDED(hr) && avHardwareContextD3D12)
            {
                hr = D3D12VideoSampleProvider::InitializeHardwareDeviceContext(avHardwareContextD3D12, deviceManager);
            }

            if (SUCCEEDED(hr))
            {
                for (auto& stream : videoStreams)
                {
                    hr = stream->SetHardwareDevice(avHardwareContextD3D11, avHardwareContextD3D12);

                    if (!SUCCEEDED(hr))
                    {
                        break;
                    }
                }
            }

            if (SUCCEEDED(hr))
            {
                // We assume can seek if duration > 0.
                if (mediaDuration.count() > 0)
                {
                    // seek to last keyframe position
                    TimeSpan lastVideoTimestamp = currentVideoStream->LastSampleTimestamp;
                    TimeSpan actualPosition;
                    Seek(lastVideoTimestamp, actualPosition, false);

                    // decode video until we are at target position
                    while (true)
                    {
                        auto sample = currentVideoStream->GetNextSample();
                        if (!sample || sample.Timestamp() >= lastVideoTimestamp)
                        {
                            break;
                        }
                    }

                    // decode audio until we are at target position
                    if (currentAudioStream)
                    {
                        TimeSpan lastAudioTimestamp = currentAudioStream->LastSampleTimestamp;
                        while (true)
                        {
                            auto sample = currentAudioStream->GetNextSample();
                            if (!sample || sample.Timestamp() >= lastAudioTimestamp)
                            {
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    void FFmpegMediaSource::OnSwitchStreamsRequested(MediaStreamSource const& sender, MediaStreamSourceSwitchStreamsRequestedEventArgs const& args)
    {
        UNREFERENCED_PARAMETER(sender);
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        try
        {
            m_pReader->Stop();
            m_pReader->Flush();

            if (currentAudioStream && args.Request().OldStreamDescriptor() == currentAudioStream->StreamDescriptor())
            {
                currentAudioStream->DisableStream();
                currentAudioStream = nullptr;
                currentAudioStreamInfo = nullptr;
            }
            if (currentVideoStream && args.Request().OldStreamDescriptor() == currentVideoStream->StreamDescriptor())
            {
                currentVideoStream->DisableStream();
                currentVideoStream = nullptr;
                currentAudioStreamInfo = nullptr;
            }

            for (auto& stream : audioStreams)
            {
                if (stream->StreamDescriptor() == args.Request().NewStreamDescriptor())
                {
                    currentAudioStream = stream;
                    currentAudioStream->EnableStream();
                }
            }
            for (auto& stream : videoStreams)
            {
                if (stream->StreamDescriptor() == args.Request().NewStreamDescriptor())
                {
                    currentVideoStream = stream;
                    currentVideoStream->EnableStream();

                    currentVideoStreamInfo = currentVideoStream->VideoInfo();
                }
            }

            isFirstSeekAfterStreamSwitch = config->General().FastSeekSmartStreamSwitching();
        }
        catch (...)
        {
            DebugMessage(L"Exception in OnSwitchStreamsRequested()!");
        }
    }

    HRESULT FFmpegMediaSource::Seek(const TimeSpan& position, TimeSpan& actualPosition, bool allowFastSeek)
    {
        DebugMessage(L"Seek\n");

        auto diffCurrent = position - currentPosition;
        auto diffLast = position - lastPosition;
        bool isSeekBeforeStreamSwitch = allowFastSeek && config->General().FastSeekSmartStreamSwitching() && !isFirstSeekAfterStreamSwitch && diffCurrent.count() > 0 && diffCurrent.count() < 5000000 && diffLast.count() > 0 && diffLast.count() < 10000000;

        bool fastSeek = allowFastSeek && config->General().FastSeek() && currentVideoStream && PlaybackSession() && !isFirstSeekAfterStreamSwitch;
        if (isSeekBeforeStreamSwitch)
        {
            return S_OK;
        }
        else if (position == currentPosition && position == lastPosition && position == lastSeek && !isFirstSeekAfterStreamSwitch && position.count() > 0)
        {
            DebugMessage(L"Skipping double seek request.\n");
            return S_OK;
        }
        else
        {
            lastSeek = position;
            return m_pReader->Seek(position, actualPosition, lastPosition, fastSeek, currentVideoStream, currentAudioStream);
        }
    }

    void FFmpegMediaSource::OnPositionChanged(MediaPlaybackSession const& sender, IInspectable const& args)
    {
        UNREFERENCED_PARAMETER(sender);
        UNREFERENCED_PARAMETER(args);
        std::lock_guard lock(mutex);
        if (isClosed || isShuttingDown)
        {
            return;
        }

        try
        {
            lastPosition = currentPosition;
            currentPosition = sender.Position();
        }
        catch (...)
        {
        }
    }

    // Static functions passed to FFmpeg
    static int FileStreamRead(void* ptr, uint8_t* buf, int bufSize)
    {
        FFmpegMediaSource* mss = reinterpret_cast<FFmpegMediaSource*>(ptr);
        ULONG bytesRead = 0;
        HRESULT hr = mss->fileStreamData->Read(buf, bufSize, &bytesRead);

        if (FAILED(hr))
        {
            return -1;
        }

        // If we succeed but don't have any bytes, assume end of file
        if (bytesRead == 0)
        {
            return AVERROR_EOF;  // Let FFmpeg know that we have reached eof
        }

        // Check encoding in case of external subtitle parser
        if (!mss->streamEncodingChecked && mss->config->IsExternalSubtitleParser && !mss->config->Subtitles().ExternalSubtitleEncoding())
        {
            // Make sure we have at least 4 bytes for BOM check
            bool isEof = false;
            while (bytesRead < (ULONG)min(bufSize, 4) && !isEof)
            {
                ULONG read = 0;
                hr = mss->fileStreamData->Read(buf + bytesRead, bufSize - bytesRead, &read);
                if (FAILED(hr))
                {
                    return -1;
                }
                else if (read == 0)
                {
                    isEof = true;
                }

                bytesRead += read;
            }

            // first check BOM
            auto encoding = TextEncodingDetect::CheckBOM(buf, bytesRead);
            if (encoding == TextEncodingDetect::None)
            {
                // if no BOM is present, make sure we read the first chunk for full probing
                while (bytesRead < (ULONG)bufSize && !isEof)
                {
                    ULONG read = 0;
                    hr = mss->fileStreamData->Read(buf + bytesRead, bufSize - bytesRead, &read);
                    if (FAILED(hr))
                    {
                        return -1;
                    }
                    else if (read == 0)
                    {
                        isEof = true;
                    }

                    bytesRead += read;
                }

                TextEncodingDetect detect;
                encoding = detect.DetectEncoding(buf, bytesRead);
            }

            mss->streamEncoding = encoding;
            mss->streamEncodingChecked = true;
        }

        return bytesRead;
    }

    // Static function to seek in file stream. Credit to Philipp Sch http://www.codeproject.com/Tips/489450/Creating-Custom-FFmpeg-IO-Context
    static int64_t FileStreamSeek(void* ptr, int64_t pos, int whence)
    {
        FFmpegMediaSource* mss = reinterpret_cast<FFmpegMediaSource*>(ptr);
        if (whence == AVSEEK_SIZE)
        {
            // get stream size
            STATSTG status;
            if (FAILED(mss->fileStreamData->Stat(&status, STATFLAG_NONAME)))
            {
                return -1;
            }
            return status.cbSize.QuadPart;
        }
        else
        {
            LARGE_INTEGER in;
            in.QuadPart = pos;
            ULARGE_INTEGER out = { 0 };

            if (FAILED(mss->fileStreamData->Seek(in, whence, &out)))
            {
                return -1;
            }

            return out.QuadPart; // Return the new position:
        }
    }


    // Static functions passed to FFmpeg
    static int InputStreamRead(void* ptr, uint8_t* buf, int bufSize)
    {
        FFmpegMediaSource* mss = reinterpret_cast<FFmpegMediaSource*>(ptr);
        ULONG bytesRead = 0;
        auto buffer = NativeBuffer::NativeBufferFactory::CreateNativeBuffer(buf, bufSize);
        auto readFunction = mss->inputStream.ReadAsync(buffer, bufSize, InputStreamOptions::None);
        auto resultBuffer = readFunction.get();

        // The buffer returned by ReadAsync may not be the same as the one we passed in. In that case, we need to copy the data to our original buffer.
        if (resultBuffer != buffer)
        {
            auto resultData = resultBuffer.data();
            auto resultSize = resultBuffer.Length();
            if (resultSize > (ULONG)bufSize)
            {
                return -1;
            }
            memcpy(buf, resultData, resultSize);
        }
        bytesRead = resultBuffer.Length();

        // If we succeed but don't have any bytes, assume end of file
        if (bytesRead == 0)
        {
            return AVERROR_EOF;  // Let FFmpeg know that we have reached eof
        }

        // Check encoding in case of external subtitle parser
        if (!mss->streamEncodingChecked && mss->config->IsExternalSubtitleParser && !mss->config->Subtitles().ExternalSubtitleEncoding())
        {
            // first check BOM
            auto encoding = TextEncodingDetect::CheckBOM(buf, bytesRead);
            if (encoding == TextEncodingDetect::None)
            {
                TextEncodingDetect detect;
                encoding = detect.DetectEncoding(buf, bytesRead);
            }

            mss->streamEncoding = encoding;
            mss->streamEncodingChecked = true;
        }

        return bytesRead;
    }


    static int IsShuttingDown(void* ptr)
    {
        FFmpegMediaSource* mss = reinterpret_cast<FFmpegMediaSource*>(ptr);
        if (mss->isShuttingDown)
        {
            return 1;
        }
        return 0;
    }
}
