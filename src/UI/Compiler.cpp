#include "UI/Compiler.hpp"

void Compiler::compile(Instrument& instrument, NodeManager& nodeManager, LinkManager& linkManager)
{
	if (&instrument != _lastInstrument)
	{
		invalidate();
		_lastInstrument = &instrument;
	}

	GraphStructure structure = buildStructure(nodeManager, linkManager);
	if (structure == _lastStructure)
	{
		applyParameterChanges(nodeManager);
		return;
	}

	applyStructureChanges(instrument, nodeManager, structure);
	_lastStructure = std::move(structure);
}

void Compiler::invalidate()
{
	_lastStructure = {};
	_lastInstrument = nullptr;
	_nodeMap.clear();
	_polyMap.clear();
}

Compiler::GraphStructure Compiler::buildStructure(NodeManager& nodeManager, LinkManager& linkManager) const
{
	GraphStructure structure;
	addToStructure(nodeManager.getMasterNode(), nodeManager, linkManager, structure);
	return structure;
}

void Compiler::addToStructure(const std::shared_ptr<Node>& node, NodeManager& nodeManager, LinkManager& linkManager, GraphStructure& structure) const
{
	if (!structure.nodes.emplace(node->id, std::type_index(typeid(*node))).second)
		return; // Already visited

	// Pins without a backend input (inputId < 0) are not part of the compiled graph
	auto inputs = getNodeInputs(node, nodeManager, linkManager);
	for (size_t pinIdx = 0; pinIdx < inputs.size() && pinIdx < node->inputs.size(); pinIdx++)
	{
		int inputId = node->inputs[pinIdx].inputId;
		if (inputId < 0) continue;

		for (auto& input : inputs[pinIdx])
		{
			structure.links.insert({ input.node->id, input.outputIndex, node->id, inputId });
			addToStructure(input.node, nodeManager, linkManager, structure);
		}
	}
}

void Compiler::applyStructureChanges(Instrument& instrument, NodeManager& nodeManager, const GraphStructure& structure)
{
	const std::shared_ptr<Node>& masterNode = nodeManager.getMasterNode();

	// Drop components of nodes that left the graph (or were replaced by a node of another type)
	for (auto it = _nodeMap.begin(); it != _nodeMap.end(); )
	{
		auto node = structure.nodes.find(it->first);
		auto previous = _lastStructure.nodes.find(it->first);
		const bool typeChanged = node != structure.nodes.end() && previous != _lastStructure.nodes.end() && node->second != previous->second;
		if (node == structure.nodes.end() || typeChanged)
			it = _nodeMap.erase(it);
		else
			++it;
	}

	// Create components for nodes that joined the graph
	for (const auto& [nodeId, type] : structure.nodes)
	{
		if (nodeId == masterNode->id || _nodeMap.count(nodeId))
			continue;
		Node* node = nodeManager.findNodeById(nodeId).get();
		NodeInfo info = nodeManager.getNodeInfo(node);
		_nodeMap[nodeId].reset(info.convertNodeToAudioComponent(node));
	}

	// Rewire every component from the links (rewiring keeps the components' state)
	for (auto& [nodeId, component] : _nodeMap)
		component->clearInputs();
	for (const auto& [source, outputSlot, target, inputId] : structure.links)
	{
		if (target != masterNode->id && source != masterNode->id)
			_nodeMap.at(target)->addInput(inputId, _nodeMap.at(source), outputSlot);
	}

	wireMaster(instrument, masterNode->id, structure);

	// Keep UI ↔ backend references in sync (nodes outside the graph point to nothing)
	nodeManager.clearAudioComponentPointers();
	masterNode->audioComponentId = instrument.master.id;
	masterNode->audioComponent = &instrument.master;
	for (auto& [nodeId, component] : _nodeMap)
	{
		const std::shared_ptr<Node>& node = nodeManager.findNodeById(nodeId);
		node->audioComponentId = component->id;
		node->audioComponent = component.get();
	}

	// Parameters of kept nodes may have changed in the same edit
	applyParameterChanges(nodeManager);
}

void Compiler::wireMaster(Instrument& instrument, unsigned int masterNodeId, const GraphStructure& structure)
{
	instrument.master.clearInputs();
	std::unordered_map<unsigned int, std::shared_ptr<Polyphony>> polyMap;

	for (const auto& [source, outputSlot, target, inputId] : structure.links)
	{
		if (target != masterNodeId)
			continue;

		const std::shared_ptr<AudioComponent>& root = _nodeMap.at(source);

		// A sub-graph driven by a MIDI source is played polyphonically
		if (!containsMidiSource(root))
		{
			instrument.master.addInput(inputId, root, outputSlot);
			continue;
		}

		std::shared_ptr<Polyphony>& poly = polyMap[source];
		if (!poly)
		{
			auto existing = _polyMap.find(source);
			const bool reused = existing != _polyMap.end();
			poly = reused ? existing->second : std::make_shared<Polyphony>();

			poly->clearInputs();
			poly->midiSource = findMidiSource(root);
			poly->addInput(Polyphony::audioTemplate, root, outputSlot);
			if (reused)
				poly->syncVoicesWithTemplate(); // Keeps sounding voices
			else
				poly->compileVoices();
		}
		instrument.master.addInput(inputId, poly);
	}

	_polyMap = std::move(polyMap);
}

void Compiler::applyParameterChanges(NodeManager& nodeManager)
{
	for (auto& [uiNodeId, component] : _nodeMap)
	{
		std::shared_ptr<Node>& node = nodeManager.findNodeById(uiNodeId);
		if (*node == component.get())
			continue;

		node->assignToAudioComponent(component.get());
		for (auto& [polyKey, poly] : _polyMap)
		{
			for (Polyphony::Voice& voice : poly->voices)
			{
				if (AudioComponent* copy = Polyphony::voiceCopy(voice, component->id))
					node->assignToAudioComponent(copy);
			}
		}
	}
}

std::vector<std::vector<Compiler::NodeConnection>> Compiler::getNodeInputs(
	const std::shared_ptr<Node>& node,
	NodeManager& nodeManager,
	LinkManager& linkManager)
{
	std::vector<std::vector<NodeConnection>> inputs;

	for (Pin& pin : node->inputs)
	{
		std::list<LinkInfo> links = linkManager.findPinLinks(pin.id, 1);
		std::vector<NodeConnection> inputNodes;

		for (LinkInfo& link : links)
		{
			std::shared_ptr<Node>& inputNode = nodeManager.findNodeByPinId(link.OutputId);
			Pin& outputPin = nodeManager.findPinById(link.OutputId);
			// Output pins on old/legacy nodes default inputId to -1 (unused);
			// normalize that to output slot 0 (the default/main output).
			int outputIndex = outputPin.inputId < 0 ? 0 : outputPin.inputId;
			inputNodes.push_back({ inputNode, outputIndex });
		}

		inputs.push_back(inputNodes);
	}

	return inputs;
}

MidiSourceComponent* Compiler::findMidiSource(const std::shared_ptr<AudioComponent>& node)
{
	if (!node) return nullptr;
	if (auto* ms = dynamic_cast<MidiSourceComponent*>(node.get())) return ms;
	for (auto& input : node->inputs)
		for (auto& child : input)
			if (auto* ms = findMidiSource(child.component)) return ms;
	return nullptr;
}

bool Compiler::containsMidiSource(const std::shared_ptr<AudioComponent>& node)
{
	return findMidiSource(node) != nullptr;
}
