#pragma once

#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <cmath>
#include <limits>
#include <utility>
#include "AudioComponent.hpp"
#include "MidiSourceComponent.hpp"
#include "AudioBackend/VoiceContext.hpp"

struct Polyphony : public AudioComponent {
	enum Inputs { audioTemplate };

	static constexpr int DEFAULT_MAX_VOICES = 8;

	// Safety net: a releasing voice is freed after this long even if its
	// release-tail components never report finished
	static constexpr double MAX_RELEASE_SECONDS = 10.0;

	// Components after the envelopes (e.g. an echo) can keep sounding once every release stage has ended:
	// a released voice is only freed after its output stayed below SILENCE_THRESHOLD (about -60 dB)
	// for SILENCE_HOLD_SECONDS, so their tail isn't cut
	static constexpr double SILENCE_THRESHOLD = 0.001;
	static constexpr double SILENCE_HOLD_SECONDS = 0.05;

	// A stolen voice is faded out over this duration before the new note starts on it,
	// avoiding the click of an instant pitch/amplitude jump
	static constexpr double STEAL_FADE_SECONDS = 0.003;

	struct Voice {
		int noteId = -1;
		bool active = false;
		bool releasing = false;
		double assignTime = 0.0;
		double releaseStartTime = 0.0;
		double lastAudibleTime = 0.0; // Last time the voice output was above SILENCE_THRESHOLD
		unsigned long assignOrder = 0; // Higher = assigned more recently
		unsigned int generation = 0; // Incremented on each voice assignment
		MidiInfo info = {};
		VoiceContext context;
		std::shared_ptr<AudioComponent> graphRoot;

		// Template component id -> this voice's copy of it
		std::unordered_map<unsigned int, std::shared_ptr<AudioComponent>> bySource;

		// Components of graphRoot with a release stage (non-owning, kept alive by graphRoot).
		// A released voice is freed once all of them have finished their release.
		std::vector<AudioComponent*> releaseNodes;

		// Voice stealing: the current note fades out, then pendingNote starts on a fresh graph.
		// pendingNote is -1 if that note was released before the fade ended.
		bool stealing = false;
		double stealStartTime = 0.0;
		int pendingNote = -1;
		int pendingVelocity = 0;
		double lastStealTime = std::numeric_limits<double>::lowest(); // When the last steal on this voice completed
	};

	int maxVoices;
	int templateOutputIndex = 0; // Which output of the template sub-graph root each voice should read
	std::vector<Voice> voices;
	MidiSourceComponent* midiSource = nullptr;
	unsigned long stealCount = 0; // Number of notes that had to steal a busy voice

	Polyphony(int maxVoices = DEFAULT_MAX_VOICES)
		: AudioComponent(), maxVoices(maxVoices)
	{
		inputs.resize(1);
		componentName = "Polyphony";
		voices.resize(maxVoices);
	}

	std::shared_ptr<AudioComponent> clone() const override {
		return std::make_shared<Polyphony>(maxVoices);
	}

	// Deep-clone the audio template sub-graph for each voice.
	// Called by the Compiler after wiring the template into inputs[audioTemplate].
	void compileVoices()
	{
		if (inputs[audioTemplate].empty())
			return;

		templateOutputIndex = inputs[audioTemplate].front().outputIndex;

		for (Voice& v : voices)
		{
			buildVoiceGraph(v);
			v.context.clear();
			deactivateVoice(v);
		}
	}

	// Bring every voice up to date after the template sub-graph was patched: existing copies
	// keep their state, new template components get a fresh copy, copies of removed components
	// are dropped, and every copy is rewired exactly like its template component.
	void syncVoicesWithTemplate()
	{
		if (inputs[audioTemplate].empty())
			return;

		const Connection& templateConnection = inputs[audioTemplate].front();
		templateOutputIndex = templateConnection.outputIndex;

		std::vector<const AudioComponent*> templateNodes;
		std::unordered_set<const AudioComponent*> visited;
		collectGraph(templateConnection.component.get(), templateNodes, visited);

		for (Voice& v : voices)
		{
			std::unordered_map<unsigned int, std::shared_ptr<AudioComponent>> copies;
			for (const AudioComponent* original : templateNodes)
			{
				auto existing = v.bySource.find(original->id);
				if (existing != v.bySource.end())
					copies[original->id] = existing->second;
				else
				{
					auto copy = original->clone();
					copy->sourceId = original->sourceId;
					copies[original->id] = copy;
				}
			}

			for (const AudioComponent* original : templateNodes)
			{
				AudioComponent& copy = *copies[original->id];
				copy.clearInputs();
				for (size_t i = 0; i < original->inputs.size(); i++)
				{
					for (const Connection& connection : original->inputs[i])
						copy.inputs[i].push_back({ copies[connection.component->id], connection.outputIndex });
				}
			}

			v.graphRoot = copies[templateConnection.component->id];
			v.bySource = std::move(copies);
			collectReleaseNodes(v);
		}
	}

	void assignVoice(int note, int velocity)
	{
		// Re-trigger if note already assigned
		for (Voice& v : voices)
		{
			if (v.stealing && v.pendingNote == note)
			{
				v.pendingVelocity = velocity;
				return;
			}
			if (!v.stealing && (v.active || v.releasing) && v.noteId == note)
			{
				startVoice(v, note, velocity, false);
				return;
			}
		}

		// Find free voice
		for (Voice& v : voices)
		{
			if (!v.active && !v.releasing)
			{
				startVoice(v, note, velocity, true);
				return;
			}
		}

		// Voice stealing: prefer the oldest release tail, then the oldest held note
		Voice* stolen = findOldest([](const Voice& v) { return !v.stealing && v.releasing; }, &Voice::releaseStartTime);
		if (!stolen)
			stolen = findOldest([](const Voice& v) { return !v.stealing && v.active; }, &Voice::assignOrder);
		// Every voice is already fading out for a steal: the newest note replaces the oldest pending one
		if (!stolen)
			stolen = findOldest([](const Voice& v) { return v.stealing; }, &Voice::stealStartTime);

		if (stolen)
		{
			stealCount++;
			if (!stolen->stealing)
			{
				stolen->stealing = true;
				stolen->stealStartTime = time;
			}
			stolen->pendingNote = note;
			stolen->pendingVelocity = velocity;
		}
	}

	void releaseVoice(int note)
	{
		for (Voice& v : voices)
		{
			// The pending note of a stolen voice was released before it could start
			if (v.stealing && v.pendingNote == note)
			{
				v.pendingNote = -1;
				return;
			}

			// A stealing voice's own note was stolen: its note-off must not affect the voice anymore
			if (!v.stealing && v.active && v.noteId == note)
			{
				v.active = false;
				if (!v.releaseNodes.empty())
				{
					// Let the release tail play out
					v.releasing = true;
					v.releaseStartTime = time;
					v.lastAudibleTime = time;
				}
				else
				{
					// No release stage — stop immediately
					deactivateVoice(v);
				}
				return;
			}
		}
	}

	// This voice's copy of the template component `templateId`, or nullptr
	static AudioComponent* voiceCopy(const Voice& v, unsigned int templateId)
	{
		auto it = v.bySource.find(templateId);
		return it != v.bySource.end() ? it->second.get() : nullptr;
	}

	void deactivateVoice(Voice& v)
	{
		v.active = false;
		v.releasing = false;
		v.stealing = false;
		v.pendingNote = -1;
		v.noteId = -1;
	}

	void computeOutputs(const AudioInfos& audioInfos) override
	{
		// Only process MIDI events once per sample (skip on second channel in stereo)
		if (midiSource && audioInfos.currentChannel == 0)
		{
			const std::vector<MidiEvent>& events = midiSource->pollMidi(audioInfos);
			for (const MidiEvent& e : events)
			{
				if (e.type == MidiEvent::NoteOn)
					assignVoice(e.note, e.velocity);
				else if (e.type == MidiEvent::NoteOff)
					releaseVoice(e.note);
			}
		}

		// Pull audio from each active voice's cloned sub-graph
		double sum = 0.0;
		for (Voice& v : voices)
		{
			if ((!v.active && !v.releasing) || !v.graphRoot)
				continue;

			// Set voice context so downstream nodes use per-voice state
			VoiceContext* prevContext = activeVoiceContext;
			activeVoiceContext = &v.context;

			v.context.noteInfo = v.info;
			v.context.releasing = v.releasing;
			v.context.generation = v.generation;

			// Pull from the cloned sub-graph (single voice)
			double voiceValue = v.graphRoot->getOutput(audioInfos, templateOutputIndex);

			if (v.stealing)
			{
				const double gain = 1.0 - (time - v.stealStartTime) / STEAL_FADE_SECONDS;
				if (gain > 0.0)
					voiceValue *= gain;
				else
				{
					// Fade done: start the pending note on a fresh copy of the graph,
					// so every component (envelopes, filters, ...) starts from silence
					voiceValue = 0.0;
					finishSteal(v);
				}
			}
			// Free releasing voices once every release stage has ended and the voice has gone quiet
			// (their state was just updated by the getOutput() call above)
			else if (v.releasing)
			{
				if (std::abs(voiceValue) > SILENCE_THRESHOLD)
					v.lastAudibleTime = time;
				const bool silent = time - v.lastAudibleTime >= SILENCE_HOLD_SECONDS;
				if ((releaseFinished(v) && silent) || time - v.releaseStartTime > MAX_RELEASE_SECONDS)
					deactivateVoice(v);
			}

			sum += voiceValue;

			activeVoiceContext = prevContext;
		}

		outputValues[0] = sum;
	}

private:
	unsigned long _assignCounter = 0;

	void startVoice(Voice& v, int note, int velocity, bool clearContext)
	{
		v.active = true;
		v.releasing = false;
		v.noteId = note;
		v.info = { note, velocity, true };
		v.generation++;
		v.assignOrder = ++_assignCounter;
		v.assignTime = time;
		if (clearContext)
			v.context.clear();
	}

	void finishSteal(Voice& v)
	{
		const int note = std::exchange(v.pendingNote, -1);

		buildVoiceGraph(v);
		deactivateVoice(v);
		v.lastStealTime = time;
		if (note >= 0)
			startVoice(v, note, v.pendingVelocity, true);
	}

	void buildVoiceGraph(Voice& v)
	{
		AudioComponent::CloneMap copies;
		v.graphRoot = inputs[audioTemplate].front().component->deepClone(copies);

		v.bySource.clear();
		for (auto& [original, copy] : copies)
			v.bySource[original->id] = copy;

		collectReleaseNodes(v);
	}

	static void collectReleaseNodes(Voice& v)
	{
		v.releaseNodes.clear();
		for (auto& [templateId, copy] : v.bySource)
		{
			if (copy->hasReleaseTail())
				v.releaseNodes.push_back(copy.get());
		}
	}

	// Oldest voice matching `eligible`, compared on `age` (smaller = older), or nullptr
	template<typename Eligible, typename Age>
	Voice* findOldest(Eligible eligible, Age Voice::* age)
	{
		Voice* oldest = nullptr;
		for (Voice& v : voices)
		{
			if (eligible(v) && (!oldest || v.*age < oldest->*age))
				oldest = &v;
		}
		return oldest;
	}

	static void collectGraph(const AudioComponent* node, std::vector<const AudioComponent*>& result, std::unordered_set<const AudioComponent*>& visited)
	{
		if (!visited.insert(node).second)
			return;
		result.push_back(node);
		for (const auto& slot : node->inputs)
			for (const Connection& connection : slot)
				collectGraph(connection.component.get(), result, visited);
	}

	static bool releaseFinished(const Voice& v)
	{
		for (const AudioComponent* node : v.releaseNodes)
		{
			if (!node->isReleaseFinished())
				return false;
		}
		return true;
	}
};
