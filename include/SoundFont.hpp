#pragma once

#include <tsf.h>
#include "path.hpp"
#include "Logger.hpp"

class SoundFont {
public:
	~SoundFont();

	bool loadSoundFontFile(const fs::path& filepath, const unsigned int& sampleRate);
	tsf* getSoundFont();
	// Incremented on every load, so users can tell when the font has changed
	unsigned int getVersion() const { return _version; }

private:
	tsf* _tinySoundFont = nullptr;
	unsigned int _version = 0;

	void deleteLoadedSoundFont();
};
