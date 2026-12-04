#pragma once

#include <map>
#include <memory>
#include <set>
#include <tuple>
#include <typeindex>
#include <unordered_map>

#include "AudioBackend/Components/Components.hpp"
#include "AudioBackend/Components/MidiSourceComponent.hpp"
#include "AudioBackend/Components/Polyphony.hpp"
#include "AudioBackend/Instrument.hpp"

#include "UI/NodeManager.hpp"
#include "UI/LinkManager.hpp"

#include "Logger.hpp"

// Turns the UI node graph into the backend AudioComponent graph.
// Each compile diffs the UI graph against the previous one: parameter-only changes are
// applied in place (to the template components and to every voice copy), so sounding
// notes are not interrupted. Structure changes rebuild the backend.
class Compiler {
public:
	void compile(Instrument& instrument, NodeManager& nodeManager, LinkManager& linkManager);

	// Force the next compile to rebuild everything (e.g. after loading a file)
	void invalidate();

private:
	// A link resolved to its source UI node plus the specific output slot
	// (AudioComponent output index) of that node the link is connected to.
	struct NodeConnection {
		std::shared_ptr<Node> node;
		int outputIndex = 0;
	};

	// Shape of the UI graph reachable from Master, compared between compiles
	struct GraphStructure {
		// { source node id, source output slot, target node id, target input id }
		using Link = std::tuple<unsigned int, int, unsigned int, int>;

		std::map<unsigned int, std::type_index> nodes; // UI node id -> node type
		std::set<Link> links;

		bool operator==(const GraphStructure& other) const { return nodes == other.nodes && links == other.links; }
		bool operator!=(const GraphStructure& other) const { return !(*this == other); }
	};

	GraphStructure _lastStructure;
	const Instrument* _lastInstrument = nullptr;

	// Maps UI node ID → template AudioComponent
	std::unordered_map<unsigned int, std::shared_ptr<AudioComponent>> _nodeMap;

	// Maps sub-graph root UI node ID → Polyphony node
	std::unordered_map<unsigned int, std::shared_ptr<Polyphony>> _polyMap;

	GraphStructure buildStructure(NodeManager& nodeManager, LinkManager& linkManager) const;
	void addToStructure(const std::shared_ptr<Node>& node, NodeManager& nodeManager, LinkManager& linkManager, GraphStructure& structure) const;

	// Rebuild the whole backend graph from the UI graph
	void rebuild(Instrument& instrument, NodeManager& nodeManager, LinkManager& linkManager);

	// Push changed UI parameters into the template components and their voice copies
	void applyParameterChanges(NodeManager& nodeManager);

	// Recursively compile a UI node and its inputs into AudioComponents
	std::shared_ptr<AudioComponent> compileNode(
		const std::shared_ptr<Node>& uiNode,
		NodeManager& nodeManager,
		LinkManager& linkManager);

	// Get the UI nodes (and the specific output slot used) connected to each input pin of a node
	static std::vector<std::vector<NodeConnection>> getNodeInputs(
		const std::shared_ptr<Node>& node,
		NodeManager& nodeManager,
		LinkManager& linkManager);

	// Check if a sub-tree contains a MidiSourceComponent
	static bool containsMidiSource(const std::shared_ptr<AudioComponent>& node);

	// Find the first MidiSourceComponent in a sub-tree
	static MidiSourceComponent* findMidiSource(const std::shared_ptr<AudioComponent>& node);
};
