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

	// Polyphonic sub-graphs, keyed by their root UI node (the node linked to Master)
	struct PolyRoot { unsigned int nodeId; int outputSlot; MidiSourceComponent* midiSource; };
	std::vector<PolyRoot> roots;
	std::unordered_map<unsigned int, std::shared_ptr<Polyphony>> polyMap;
	for (const auto& [source, outputSlot, target, inputId] : structure.links)
	{
		if (target != masterNodeId || polyMap.count(source))
			continue;
		if (MidiSourceComponent* midiSource = findMidiSource(_nodeMap.at(source)))
		{
			polyMap[source] = nullptr;
			roots.push_back({ source, outputSlot, midiSource });
		}
	}

	// Reuse the existing Polyphony nodes so sounding voices survive the edit. Each one is claimed
	// at most once: first by an unchanged root, then by a new root driven by the same MIDI source
	// (e.g. an effect appended at the end of the chain changes the root)
	std::unordered_set<const Polyphony*> claimed;
	for (const PolyRoot& root : roots)
	{
		auto existing = _polyMap.find(root.nodeId);
		if (existing != _polyMap.end())
		{
			polyMap[root.nodeId] = existing->second;
			claimed.insert(existing->second.get());
		}
	}
	for (const PolyRoot& root : roots)
	{
		if (polyMap[root.nodeId])
			continue;
		for (auto& [oldRoot, poly] : _polyMap)
		{
			if (poly->midiSource == root.midiSource && claimed.insert(poly.get()).second)
			{
				polyMap[root.nodeId] = poly;
				break;
			}
		}
	}

	// Point each Polyphony at its template and bring its voices up to date
	for (const PolyRoot& root : roots)
	{
		std::shared_ptr<Polyphony>& poly = polyMap[root.nodeId];
		const bool reused = poly != nullptr;
		if (!reused)
			poly = std::make_shared<Polyphony>();

		poly->clearInputs();
		poly->midiSource = root.midiSource;
		poly->addInput(Polyphony::audioTemplate, _nodeMap.at(root.nodeId), root.outputSlot);
		if (reused)
		{
			poly->syncVoicesWithTemplate(); // Keeps sounding voices
		}
		else
		{
			poly->compileVoices();
			// The MIDI source may have kept its state across the edit: re-announce held keys,
			// otherwise this new Polyphony would only hear about keys pressed from now on
			bool sharedSource = false;
			for (const PolyRoot& other : roots)
				sharedSource |= other.nodeId != root.nodeId && other.midiSource == root.midiSource;
			if (!sharedSource)
				root.midiSource->resendHeldNotes();
		}
	}

	for (const auto& [source, outputSlot, target, inputId] : structure.links)
	{
		if (target != masterNodeId)
			continue;

		auto poly = polyMap.find(source);
		if (poly != polyMap.end())
			instrument.master.addInput(inputId, poly->second);
		else
			instrument.master.addInput(inputId, _nodeMap.at(source), outputSlot);
	}

	_polyMap = std::move(polyMap);
}

void Compiler::applyParameterChanges(NodeManager& nodeManager)
{
	for (auto& [uiNodeId, component] : _nodeMap)
	{
		std::shared_ptr<Node>& node = nodeManager.findNodeById(uiNodeId);

		// A node deleted and recreated with the same id and links within one frame leaves the
		// structure unchanged, but the new UI node does not point to its component yet
		if (node->audioComponent != component.get())
		{
			node->audioComponentId = component->id;
			node->audioComponent = component.get();
		}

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
