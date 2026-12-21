#pragma once

#include <vector>
#include "AudioComponent.hpp"

struct MidiSourceComponent : public AudioComponent {
	MidiSourceComponent() : AudioComponent() {}
	virtual ~MidiSourceComponent() {}

	// Events of the current time step. A source can drive several Polyphony nodes (one Keyboard node
	// linked to several Master inputs): the events are computed once per time step and every caller
	// gets the same ones, instead of the first caller consuming them.
	const std::vector<MidiEvent>& pollMidi(const AudioInfos& audioInfos)
	{
		if (!_polled || _lastPollTime != time)
		{
			_events = processMidi(audioInfos);
			_lastPollTime = time;
			_polled = true;
		}
		return _events;
	}

	// Send a NoteOn again for every key still held on the next processMidi (e.g. for a new listener)
	virtual void resendHeldNotes() {}

	void computeOutputs(const AudioInfos& audioInfos) override
	{
		// MidiSourceComponents produce MIDI events, not audio
		outputValues[0] = 0.0;
	}

protected:
	// Compute the events since the previous call (called at most once per time step, through pollMidi)
	virtual std::vector<MidiEvent> processMidi(const AudioInfos& audioInfos) = 0;

private:
	std::vector<MidiEvent> _events;
	double _lastPollTime = 0.0;
	bool _polled = false;
};
