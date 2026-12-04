#include "UI/Compiler.hpp"

void Compiler::compile(Instrument& instrument, NodeManager& nodeManager, LinkManager& linkManager)
{
	GraphStructure structure = buildStructure(nodeManager, linkManager);

	if (&instrument != _lastInstrument || structure != _lastStructure)
	{
		rebuild(instrument, nodeManager, linkManager);
		_lastStructure = std::move(structure);
		_lastInstrument = &instrument;
	}
	else
		applyParameterChanges(nodeManager);
}

void Compiler::invalidate()
{
	_lastStructure = {};
	_lastInstrument = nullptr;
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

	// Same traversal as compileNode(), so the structure describes exactly what gets compiled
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

void Compiler::rebuild(Instrument& instrument, NodeManager& nodeManager, LinkManager& linkManager)
{
	// Components of nodes no longer reachable from Master are freed by this
	// rebuild; reachable nodes get their pointer back in compileNode().
	nodeManager.clearAudioComponentPointers();

	const auto& masterNode = nodeManager.getMasterNode();
	masterNode->audioComponentId = instrument.master.id;
	masterNode->audioComponent = &instrument.master;

	instrument.master.clearInputs();
	_nodeMap.clear();
	_polyMap.clear();

	auto masterInputs = getNodeInputs(masterNode, nodeManager, linkManager);
	for (size_t pinIdx = 0; pinIdx < masterInputs.size() && pinIdx < masterNode->inputs.size(); pinIdx++)
	{
		int inputId = masterNode->inputs[pinIdx].inputId;
		if (inputId < 0) continue;

		for (auto& inputNode : masterInputs[pinIdx])
		{
			auto component = compileNode(inputNode.node, nodeManager, linkManager);
			if (!component) continue;

			// A sub-tree driven by a MIDI source is played polyphonically
			if (containsMidiSource(component))
			{
				auto poly = std::make_shared<Polyphony>();
				poly->midiSource = findMidiSource(component);
				poly->addInput(Polyphony::audioTemplate, component, inputNode.outputIndex);
				poly->compileVoices();
				_polyMap[inputNode.node->id] = poly;
				instrument.master.addInput(inputId, poly);
			}
			else
				instrument.master.addInput(inputId, component, inputNode.outputIndex);
		}
	}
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

std::shared_ptr<AudioComponent> Compiler::compileNode(
	const std::shared_ptr<Node>& uiNode,
	NodeManager& nodeManager,
	LinkManager& linkManager)
{
	if (!uiNode || uiNode->type == MasterUI)
		return nullptr;

	// Already compiled during this rebuild (node shared by several paths)
	auto it = _nodeMap.find(uiNode->id);
	if (it != _nodeMap.end())
		return it->second;

	NodeInfo info = nodeManager.getNodeInfo(uiNode.get());
	std::shared_ptr<AudioComponent> component(info.convertNodeToAudioComponent(uiNode.get()));
	_nodeMap[uiNode->id] = component; // Registered before recursing so shared inputs (and cycles) reuse it

	uiNode->audioComponentId = component->id;
	uiNode->audioComponent = component.get();

	auto inputs = getNodeInputs(uiNode, nodeManager, linkManager);
	for (size_t pinIdx = 0; pinIdx < inputs.size() && pinIdx < uiNode->inputs.size(); pinIdx++)
	{
		int inputId = uiNode->inputs[pinIdx].inputId;
		if (inputId < 0) continue;

		for (auto& childUiNode : inputs[pinIdx])
		{
			auto childComponent = compileNode(childUiNode.node, nodeManager, linkManager);
			if (childComponent)
				component->addInput(inputId, childComponent, childUiNode.outputIndex);
		}
	}

	return component;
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
