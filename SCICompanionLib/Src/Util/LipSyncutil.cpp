/***************************************************************************
	Copyright (c) 2020 Philip Fortier

	This program is free software; you can redistribute it and/or
	modify it under the terms of the GNU General Public License
	as published by the Free Software Foundation; either version 2
	of the License, or (at your option) any later version.

	This program is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.
***************************************************************************/
#include "stdafx.h"
#include <sphelper.h>
#include "sapi_lipsync.h"
#include "phone_estimate.h"
#include "LipSyncUtil.h"
#include "PhonemeMap.h"
#include "Sync.h"
#include <locale>
#include <codecvt>
#include "SoundUtil.h"
#include "AppState.h"
#include <regex>
#include <algorithm>

// 60 ticks per second
uint16_t MillisecondsToSCITicks(long ms)
{
	return (uint16_t)(ms * SCITicksPerSecond / 1000);
}

int SCITicksToMilliseconds(int ticks)
{
	return ticks * 1000 / SCITicksPerSecond;
}

void AddSyncEntry(SyncComponent &sync, uint16_t ticks, uint16_t cel)
{
	if (sync.Entries.back().Tick == ticks)
	{
		// If it's the same ticks as the last one (possible, because SAPI is higher resoution than SCI)
		// then replace
		sync.Entries.back().Cel = cel;
	}
	else
	{
		// Otherwise add
		sync.Entries.emplace_back(ticks, cel);
	}
}

std::string RemoveVocalCues(const std::string text)
{
	// Stage directions (according to ScummVM: anything between parentheses that doesn't
	// contain lower case letters or digits)
	std::regex pattern1("\\([^)a-z0-9]+\\)");
	std::string temp = std::regex_replace(text, pattern1, "");
	// Font and color markups (e.g. |f5| )
	std::regex pattern2("\\|[^|]+\\|");
	return std::regex_replace(temp, pattern2, "");
}

std::unique_ptr<SyncComponent> CreateLipSyncComponentFromPhonemes(const PhonemeMap &phonemeMap, const std::vector<alignment_result> &alignments)
{
	std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>> converter;

	std::unique_ptr<SyncComponent> syncComponent = std::make_unique<SyncComponent>();

	uint16_t silenceCel = (uint16_t)phonemeMap.PhonemeToCel("x");
	if (silenceCel == 0xffff)
	{
		silenceCel = 0;
	}

	// Ensure we start with silence.
	syncComponent->Entries.emplace_back(0, silenceCel);

	for (const auto &alignment : alignments)
	{
		if (alignment.m_phonemes.empty() ||
			alignment.m_phonemeEndTimes.size() != alignment.m_phonemes.size())
		{
			continue; // malformed word, skip it
		}
		for (size_t i = 0; i < alignment.m_phonemes.size(); i++)
		{
			uint16_t cel = phonemeMap.PhonemeToCel(converter.to_bytes(alignment.m_phonemes[i]));
			if (cel != 0xffff)
			{
				long startTime;
				if (i == 0)
				{
					startTime = alignment.m_msStart;
				}
				else
				{
					startTime = alignment.m_phonemeEndTimes[i - 1];
				}
				uint16_t ticks = MillisecondsToSCITicks(startTime);
				AddSyncEntry(*syncComponent, ticks, cel);
			}
		}

	}

	// Add on a closing marker. Possibly this will overlap the last phoneme? How do we tell it to return to silence?
	uint16_t finalTicks = alignments.empty() ? 0 : MillisecondsToSCITicks(alignments.back().m_msEnd);
	AddSyncEntry(*syncComponent, finalTicks, silenceCel);
	// Sierra sync resources don't always end with 0xffff. So I'm not sure what I'm supposed to do.

	return syncComponent;
}

static std::wstring NormalizeForSapi(const std::wstring& in)
{
	std::wstring out;
	for (wchar_t c : in)
	{
		switch (c)
		{
		case 0x2018: case 0x2019: out += L'\''; break;          // curly apostrophes
		case 0x201C: case 0x201D: out += L' ';  break;          // curly quotes
		case 0x2013: case 0x2014: case 0x2026: out += L' '; break; // dashes, ellipsis
		default: out += c;
		}
	}
	out = std::regex_replace(out, std::wregex(L"\\[[^\\]]*\\]"), L" "); // [laughs]
	out = std::regex_replace(out, std::wregex(L"\\*[^*]*\\*"), L" ");   // *sigh*
	return out;
}

// ---------- One SAPI pass ----------
// Empty text => textless. Results are finalized (silence 'x' entries included).
static bool RunSapiPass(const std::wstring& wfilename, const std::wstring& text, long timeoutMs, std::vector<alignment_result>& results)
{
	phoneme_estimator estimator;
	std::unique_ptr<sapi_lipsync> lipSync;
	bool started = false;
	if (text.empty())
	{
		auto p = std::make_unique<sapi_textless_lipsync>(&estimator);
		started = p->lipsync(wfilename);
		lipSync = std::move(p);
	}
	else
	{
		auto p = std::make_unique<sapi_textbased_lipsync>(&estimator);
		started = p->lipsync(wfilename, text);
		lipSync = std::move(p);
	}

	if (!started)
	{
		OutputDebugStringA("LipSync: SAPI failed to start\n");
		return false;
	}

	// Apparently, even though this is not a UI thread, we need to pump messages.
	DWORD startTick = GetTickCount();
	MSG msg;
	while (!lipSync->isDone())
	{
		while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
		if ((long)(GetTickCount() - startTick) > timeoutMs)
		{
			OutputDebugStringA("LipSync: SAPI pass timed out\n");
			break;
		}
		Sleep(1);
	}
	lipSync->finalize_phoneme_alignment();
	results = lipSync->get_phoneme_alignment();
	return true;
}

void CreateLipSyncDataFromWav(const std::string& wavePath, const std::string& optionalTextIn, std::vector<alignment_result>& rawResults)
{
	HRESULT hrCoinit = CoInitialize(nullptr);
	if (!SUCCEEDED(hrCoinit))
	{
		return;
	}
	try
	{
		std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>> converter;
		std::wstring wWavePath = converter.from_bytes(wavePath);
		std::wstring text = NormalizeForSapi(converter.from_bytes(RemoveVocalCues(optionalTextIn)));

		// audio-only pass (always runs; it's the fallback)
		std::vector<alignment_result> textless;
		RunSapiPass(wWavePath, L"", 120000, textless);
		rawResults = textless;

		if (!text.empty())
		{
			std::vector<alignment_result> textBased;
			if (RunSapiPass(wWavePath, text, 120000, textBased))
			{
				// 1. words only, then drop lone fragments at either end
				std::vector<alignment_result> words;
				for (auto& a : textBased)
				{
					if (!a.m_orthography.empty()) words.push_back(a);
				}
				while (words.size() > 1 &&
					(words[1].m_msStart - words[0].m_msEnd) > max(200L, words[0].m_msEnd - words[0].m_msStart))
					words.erase(words.begin());
				while (words.size() > 1 &&
					(words.back().m_msStart - words[words.size() - 2].m_msEnd) > max(200L, words.back().m_msEnd - words.back().m_msStart))
					words.pop_back();

				if (!words.empty())
				{
					// 2. flatten to phoneme segments. Text words win; audio-only phonemes
					// are kept only where their midpoint is outside every text word.
					struct Seg { long s, e; std::wstring ph; std::wstring word; };
					std::vector<Seg> segs;

					auto addSegs = [&](const alignment_result& a, bool isAudio)
					{
						if (a.m_phonemes.empty() || a.m_phonemeEndTimes.size() != a.m_phonemes.size()) return;
						long pos = a.m_msStart;
						bool first = true;
						for (size_t i = 0; i < a.m_phonemes.size(); i++)
						{
							long end = a.m_phonemeEndTimes[i];
							if (end > pos)
							{
								long mid = (pos + end) / 2;
								bool insideText = false;
								if (isAudio)
								{
									for (auto& w : words)
									{
										if (mid >= w.m_msStart && mid < w.m_msEnd) { insideText = true; break; }
									}
								}
								if (!insideText)
								{
									segs.push_back({ pos, end, a.m_phonemes[i], first ? a.m_orthography : std::wstring() });
									first = false;
								}
							}
							pos = end;
						}
					};

					for (auto& w : words) addSegs(w, false);
					for (auto& b : textless)
					{
						if (!b.m_orthography.empty()) addSegs(b, true);
					}

					std::stable_sort(segs.begin(), segs.end(),
						[](const Seg& x, const Seg& y) { return x.s < y.s; });

					// 3. one single-phoneme entry per segment, with silence in remaining gaps
					std::vector<alignment_result> out;
					long lastEnd = 0;
					for (auto& sg : segs)
					{
						long start = max(sg.s, lastEnd);   // never go backwards
						if (sg.e <= start) continue;
						if (start - lastEnd > 20)
						{
							alignment_result s;
							s.m_msStart = lastEnd;
							s.m_msEnd = start;
							s.m_phonemes.push_back(L"x");
							s.m_phonemeEndTimes.push_back(start);
							out.push_back(s);
						}
						alignment_result a;
						a.m_orthography = sg.word;
						a.m_msStart = start;
						a.m_msEnd = sg.e;
						a.m_phonemes.push_back(sg.ph);
						a.m_phonemeEndTimes.push_back(sg.e);
						out.push_back(a);
						lastEnd = sg.e;
					}
					if (!out.empty()) rawResults = std::move(out);
				}
			}
		}
	}
	catch (...)
	{
		OutputDebugStringA("LipSync: exception during lipsync\n");
	}
	CoUninitialize();
}

std::unique_ptr<SyncComponent> CreateLipSyncComponentFromAudioAndPhonemes(const AudioComponent &audio, const std::string &optionalTextIn, const PhonemeMap &phonemeMap, std::vector<alignment_result> *optRawResults)
{
	std::unique_ptr<SyncComponent> result;

	char szTempFilename[MAX_PATH];
	if (GetTempFileName(appState->GetResourceMap().Helper().GameFolder.c_str(), "LIP", 0, szTempFilename))
	{
		std::string tempWaveFilename = szTempFilename;
		WriteWaveFile(tempWaveFilename, audio);

		std::vector<alignment_result> phonemeAlignment;
		CreateLipSyncDataFromWav(tempWaveFilename, optionalTextIn, phonemeAlignment);
		if (optRawResults)
		{
			*optRawResults = phonemeAlignment;
		}

		result = CreateLipSyncComponentFromPhonemes(phonemeMap, phonemeAlignment);

		deletefile(tempWaveFilename);
	}
	return result;
}
