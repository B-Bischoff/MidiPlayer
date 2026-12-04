#include "AudioBackend/Components/AudioComponent.hpp"
#include "AudioBackend/Components/MidiSourceComponent.hpp"

bool AudioComponent::isMidiSource() const
{
	return dynamic_cast<const MidiSourceComponent*>(this) != nullptr;
}

std::shared_ptr<AudioComponent> AudioComponent::deepClone(CloneMap& copies) const
{
	auto existing = copies.find(this);
	if (existing != copies.end())
		return existing->second;

	auto copy = clone();
	copy->sourceId = sourceId;
	copies[this] = copy; // Registered before recursing so shared inputs (and cycles) reuse it
	copy->inputs.resize(inputs.size());

	for (size_t i = 0; i < inputs.size(); i++)
	{
		for (const auto& child : inputs[i])
			copy->inputs[i].push_back({ child.component->deepClone(copies), child.outputIndex });
	}

	return copy;
}

std::shared_ptr<AudioComponent> AudioComponent::deepClone() const
{
	CloneMap copies;
	return deepClone(copies);
}
