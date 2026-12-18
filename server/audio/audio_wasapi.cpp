/*
 * WiVRn VR streaming
 * Copyright (C) 2026  Kyle Graehl
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "audio_wasapi.h"

#include "audio_pcm_convert.h"
#include "audio_pcm_sender.h"
#include "util/u_logging.h"

#include <windows.h>

#include <audioclient.h>
#include <avrt.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <wrl/client.h>

#include <chrono>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;

namespace
{
namespace convert = wivrn::audio_convert;

// Shared-mode loopback buffer. Polling every 5 ms drains it long before
// it fills, the sender then trims anything beyond 100 ms.
constexpr REFERENCE_TIME buffer_duration_hns = 200 * 10'000;
constexpr DWORD poll_interval_ms = 5;
constexpr auto device_check_interval = 500ms;
constexpr DWORD retry_delay_ms = 1000;

// Accepted headset speaker formats.
constexpr uint8_t min_channels = 1;
constexpr uint8_t max_channels = 8;
constexpr uint32_t min_sample_rate = 8'000;
constexpr uint32_t max_sample_rate = 192'000;

std::string hresult_string(HRESULT hr)
{
	std::ostringstream str;
	str << "0x" << std::hex << uint32_t(hr) << " (" << std::system_category().message(hr) << ")";
	return str.str();
}

struct com_error : std::runtime_error
{
	HRESULT hr;
	com_error(const char * what, HRESULT hr) :
	        std::runtime_error(std::string(what) + " failed: " + hresult_string(hr)), hr(hr) {}
};

void check(HRESULT hr, const char * what)
{
	if (FAILED(hr))
		throw com_error(what, hr);
}

std::optional<convert::source_format> parse_format(const WAVEFORMATEX & format)
{
	convert::source_format result{
	        .sample_rate = format.nSamplesPerSec,
	        .channels = format.nChannels,
	        .frame_bytes = format.nBlockAlign,
	};

	WORD tag = format.wFormatTag;
	if (tag == WAVE_FORMAT_EXTENSIBLE && format.cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))
	{
		const auto & ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE &>(format);
		result.channel_mask = ext.dwChannelMask;
		if (IsEqualGUID(ext.SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT))
			tag = WAVE_FORMAT_IEEE_FLOAT;
		else if (IsEqualGUID(ext.SubFormat, KSDATAFORMAT_SUBTYPE_PCM))
			tag = WAVE_FORMAT_PCM;
		else
			return std::nullopt;
	}

	if (tag == WAVE_FORMAT_IEEE_FLOAT && format.wBitsPerSample == 32)
		result.type = convert::sample_type::f32;
	else if (tag == WAVE_FORMAT_PCM && format.wBitsPerSample == 16)
		result.type = convert::sample_type::s16;
	else if (tag == WAVE_FORMAT_PCM && format.wBitsPerSample == 24)
		result.type = convert::sample_type::s24;
	else if (tag == WAVE_FORMAT_PCM && format.wBitsPerSample == 32)
		result.type = convert::sample_type::s32;
	else
		return std::nullopt;
	return result;
}

const char * type_name(convert::sample_type type)
{
	switch (type)
	{
		case convert::sample_type::f32:
			return "f32";
		case convert::sample_type::s16:
			return "s16";
		case convert::sample_type::s24:
			return "s24";
		case convert::sample_type::s32:
			return "s32";
	}
	return "?";
}

std::wstring endpoint_id_of(IMMDevice & device)
{
	LPWSTR id = nullptr;
	check(device.GetId(&id), "IMMDevice::GetId");
	std::wstring result(id);
	CoTaskMemFree(id);
	return result;
}

struct co_task_deleter
{
	void operator()(void * p) const
	{
		CoTaskMemFree(p);
	}
};

struct handle_deleter
{
	void operator()(HANDLE h) const
	{
		if (h)
			CloseHandle(h);
	}
};
using unique_handle = std::unique_ptr<std::remove_pointer_t<HANDLE>, handle_deleter>;
} // namespace

namespace wivrn::wasapi
{
class device : public audio_device
{
public:
	device(const wivrn::from_headset::headset_info_packet & info, wivrn_session & session) :
	        sample_rate(info.speaker->sample_rate),
	        num_channels(info.speaker->num_channels),
	        speaker_sender(session, info.speaker->sample_rate, info.speaker->num_channels),
	        stop_event(CreateEventW(nullptr, TRUE, FALSE, nullptr))
	{
		if (!stop_event)
			throw std::system_error(int(GetLastError()), std::system_category(), "CreateEvent");

		// The microphone is not advertised, so the headset does not send it.
		desc.speaker = {
		        .num_channels = info.speaker->num_channels,
		        .sample_rate = info.speaker->sample_rate,
		};
		if (info.microphone)
			std::cerr << "WASAPI: headset microphone return is not supported on Windows\n";
	}

	~device() override
	{
		pause();
	}

	void process_mic_data(wivrn::audio_data &&) override
	{
	}

	void pause() override
	{
		std::lock_guard lock(state_mutex);
		speaker_sender.pause();
		if (capture_thread.joinable())
		{
			capture_thread.request_stop();
			SetEvent(stop_event.get());
			capture_thread.join();
		}
	}

	void resume() override
	{
		std::lock_guard lock(state_mutex);
		if (!capture_thread.joinable())
		{
			ResetEvent(stop_event.get());
			capture_thread = std::jthread([this](std::stop_token stop) { run(stop); });
		}
		speaker_sender.resume(desc);
	}

private:
	enum class session_end
	{
		stopped,
		device_changed,
	};

	void run(std::stop_token stop)
	{
		HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		if (FAILED(hr))
		{
			std::cerr << "WASAPI: CoInitializeEx failed: " << hresult_string(hr) << "\n";
			return;
		}

		DWORD task_index = 0;
		HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &task_index);

		std::string last_error;
		while (!stop.stop_requested())
		{
			try
			{
				if (capture(stop) == session_end::stopped)
					break;
				last_error.clear();
				continue; // reopen the new default device immediately
			}
			catch (const std::exception & e)
			{
				// Report each distinct failure once, then keep retrying so
				// that a device plugged in later starts streaming.
				if (e.what() != last_error)
				{
					last_error = e.what();
					std::cerr << "WASAPI: loopback capture unavailable: " << last_error << ", retrying\n";
				}
			}
			WaitForSingleObject(stop_event.get(), retry_delay_ms);
		}

		if (mmcss)
			AvRevertMmThreadCharacteristics(mmcss);
		CoUninitialize();
	}

	// All COM objects are scoped to this call, so they are released before
	// CoUninitialize on the same thread.
	session_end capture(std::stop_token stop)
	{
		ComPtr<IMMDeviceEnumerator> enumerator;
		check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)), "CoCreateInstance(MMDeviceEnumerator)");

		ComPtr<IMMDevice> endpoint;
		check(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &endpoint), "GetDefaultAudioEndpoint");
		std::wstring endpoint_id = endpoint_id_of(*endpoint.Get());

		ComPtr<IAudioClient> client;
		check(endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client), "IMMDevice::Activate");

		WAVEFORMATEX * mix_raw = nullptr;
		check(client->GetMixFormat(&mix_raw), "IAudioClient::GetMixFormat");
		std::unique_ptr<WAVEFORMATEX, co_task_deleter> mix(mix_raw);

		auto format = parse_format(*mix);
		if (!format)
		{
			std::ostringstream str;
			str << "unsupported mix format tag 0x" << std::hex << mix->wFormatTag << std::dec << " with " << mix->wBitsPerSample << " bits";
			throw std::runtime_error(str.str());
		}
		convert::pcm_converter converter(*format, sample_rate, num_channels);

		check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, buffer_duration_hns, 0, mix.get(), nullptr),
		      "IAudioClient::Initialize(loopback)");
		ComPtr<IAudioCaptureClient> capture_client;
		check(client->GetService(IID_PPV_ARGS(&capture_client)), "IAudioClient::GetService");
		check(client->Start(), "IAudioClient::Start");

		std::cerr << "WASAPI: loopback capture started (" << format->sample_rate << " Hz, "
		          << format->channels << " ch " << type_name(format->type) << " -> "
		          << sample_rate << " Hz, " << int(num_channels) << " ch s16)\n";

		session_end result = session_end::stopped;
		std::vector<int16_t> converted;
		auto next_device_check = std::chrono::steady_clock::now() + device_check_interval;
		try
		{
			while (!stop.stop_requested())
			{
				if (WaitForSingleObject(stop_event.get(), poll_interval_ms) == WAIT_OBJECT_0)
					break;

				if (!drain(*capture_client.Get(), converter, converted))
				{
					result = session_end::device_changed;
					break;
				}

				if (auto now = std::chrono::steady_clock::now(); now >= next_device_check)
				{
					next_device_check = now + device_check_interval;
					ComPtr<IMMDevice> current;
					HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &current);
					if (FAILED(hr) || endpoint_id_of(*current.Get()) != endpoint_id)
					{
						result = session_end::device_changed;
						break;
					}
				}
			}
		}
		catch (...)
		{
			client->Stop();
			throw;
		}

		client->Stop();
		if (result == session_end::device_changed)
			std::cerr << "WASAPI: default playback device changed or was removed, reopening\n";
		else
			std::cerr << "WASAPI: loopback capture stopped\n";
		return result;
	}

	// Returns false when the endpoint is no longer usable.
	bool drain(IAudioCaptureClient & capture_client, convert::pcm_converter & converter, std::vector<int16_t> & converted)
	{
		converted.clear();
		while (true)
		{
			UINT32 packet_frames = 0;
			HRESULT hr = capture_client.GetNextPacketSize(&packet_frames);
			if (hr == AUDCLNT_E_DEVICE_INVALIDATED)
				return false;
			check(hr, "IAudioCaptureClient::GetNextPacketSize");
			if (packet_frames == 0)
				break;

			BYTE * data = nullptr;
			UINT32 frames = 0;
			DWORD flags = 0;
			hr = capture_client.GetBuffer(&data, &frames, &flags, nullptr, nullptr);
			if (hr == AUDCLNT_S_BUFFER_EMPTY)
				break;
			if (hr == AUDCLNT_E_DEVICE_INVALIDATED)
				return false;
			check(hr, "IAudioCaptureClient::GetBuffer");

			converter.process((flags & AUDCLNT_BUFFERFLAGS_SILENT) ? nullptr : data, frames, converted);
			hr = capture_client.ReleaseBuffer(frames);
			if (hr == AUDCLNT_E_DEVICE_INVALIDATED)
				return false;
			check(hr, "IAudioCaptureClient::ReleaseBuffer");
		}

		if (!converted.empty())
			speaker_sender.push_pcm_s16(std::span(
			        reinterpret_cast<const uint8_t *>(converted.data()),
			        converted.size() * sizeof(int16_t)));
		return true;
	}

	const uint32_t sample_rate;
	const uint8_t num_channels;
	to_headset::audio_stream_description desc;
	audio_pcm_sender speaker_sender;
	unique_handle stop_event;
	std::mutex state_mutex;
	// Declared last: joined in pause() before the members it uses go away.
	std::jthread capture_thread;
};
} // namespace wivrn::wasapi

std::unique_ptr<wivrn::audio_device> wivrn::create_wasapi_handle(
        const std::string &,
        const std::string &,
        const std::string &,
        const std::string &,
        const wivrn::from_headset::headset_info_packet & info,
        wivrn::wivrn_session & session)
{
	if (!info.speaker)
		return nullptr;

	// Validate the headset's request before allocating the sender or
	// starting capture: it sizes packets and drives the resampler.
	const auto & speaker = *info.speaker;
	if (speaker.num_channels < min_channels || speaker.num_channels > max_channels ||
	    speaker.sample_rate < min_sample_rate || speaker.sample_rate > max_sample_rate)
	{
		U_LOG_W("WASAPI: unsupported headset speaker format (%u ch, %u Hz), speaker audio disabled",
		        unsigned(speaker.num_channels),
		        unsigned(speaker.sample_rate));
		return nullptr;
	}

	try
	{
		return std::make_unique<wivrn::wasapi::device>(info, session);
	}
	catch (const std::exception & e)
	{
		U_LOG_W("WASAPI backend creation failed: %s", e.what());
		return nullptr;
	}
}
