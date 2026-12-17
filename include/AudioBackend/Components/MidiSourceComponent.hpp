#pragma once

#include <vector>
#include "AudioComponent.hpp"

struct MidiSourceComponent : public AudioComponent {
	MidiSourceComponent() : AudioComponent() {}
	virtual ~MidiSourceComponent() {}

	virtual std::vector<MidiEvent> processMidi(const AudioInfos& audioInfos) = 0;

	// Send a NoteOn again for every key still held on the next processMidi (e.g. for a new listener)
	virtual void resendHeldNotes() {}

	void computeOutputs(const AudioInfos& audioInfos) override
	{
		// MidiSourceComponents produce MIDI events, not audio
		outputValues[0] = 0.0;
	}
};
