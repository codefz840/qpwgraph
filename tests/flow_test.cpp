// Self-check of the audio flow column sorting, port picking and path tracing.
#include "qpwgraph_flow.h"

#undef NDEBUG
#include <cassert>

typedef qpwgraph_flow_graph Graph;

// Ports are given as in "o1 m2 i3" (output, monitor, input).
static Graph::Node node ( uint id, const char *media_class,
	const char *app, const char *ports, bool device = false,
	const char *group = "" )
{
	Graph::Node n;
	n.id = id;
	n.key = QString("n%1").arg(id);
	n.name = QString("node%1").arg(id);
	n.app = app;
	n.media_class = media_class;
	n.link_group = group;
	n.device = device;
	for (const QString& s : QString(ports).split(' ')) {
		Graph::Port port;
		port.key = n.key + s;
		port.output = !s.startsWith('i');
		port.monitor = s.startsWith('m');
		n.ports.append(port);
	}
	return n;
}

int main (void)
{
	assert(Graph::nodeColumn(node(1, "", "", "i1 o1")) == Graph::Mixes);
	assert(Graph::nodeColumn(node(1, "", "", "o1")) == Graph::Channels);
	assert(Graph::nodeColumn(node(1, "", "", "i1")) == Graph::Outputs);
	assert(Graph::nodeColumn(node(1, "Video/Source", "", "o1", true)) == Graph::Channels);

	Graph::Node muted = node(4, "Audio/Sink", "", "i1 i2 m1 m2", true);
	muted.muted = true;
	Graph::Node renamed = node(5, "Audio/Sink", "", "i1 i2 m1 m2");
	renamed.alias = "My Mix";

	const Graph g = Graph::build({
		node(1, "Audio/Source", "", "o1", true),
		node(2, "Stream/Output/Audio", "App", "o1 o2"),
		node(3, "Stream/Output/Audio", "App", "o1"),
		muted, renamed,
		node(6, "Audio/Sink", "", "i1 m1", false, "fx"),
		node(7, "Stream/Output/Audio", "", "o1", false, "fx"),
		node(8, "Stream/Input/Audio", "Rec", "i1"),
		node(9, "", "Loop", "i1 o1") },
		// A stereo link, a feed-back cycle, one to itself, an unknown port.
		{ {"n2o1", "n5i1"}, {"n2o2", "n5i2"}, {"n5m1", "n6i1"},
		  {"n7o1", "n4i1"}, {"n7o1", "n5i1"}, {"n1o1", "n8i1"},
		  {"n9o1", "n9i1"}, {"n99o1", "n4i1"} });

	const auto card = [&g](const char *key) {
		const int i = g.findCard(key);
		assert(i >= 0);
		return i;
	};

	// Two streams, one application; two halves, one filter.
	assert(g.cards.count() == 10);
	assert(g.edges.count() == 3 + 6);
	assert(g.cards.at(card("app:App")).column == Graph::Inputs);
	assert(g.cards.at(card("app:App")).node.isEmpty());
	assert(g.cards.at(card("n1")).column == Graph::Channels);
	assert(g.cards.at(card("n5")).column == Graph::Mixes);
	assert(g.cards.at(card("n5")).title == "My Mix");
	assert(g.cards.at(card("n8")).column == Graph::Outputs);
	assert(g.cards.at(card("group:fx")).title == "node6");
	assert(g.cards.at(card("group:fx")).ports.count() == 3);
	assert(g.cards.at(card("n4")).muted);

	// Controls belong to the channel, never to its owner.
	assert(g.cards.at(card("app:App")).volume < 0.0f);
	assert(!g.cards.at(card("app:App")).metered);
	assert(g.cards.at(card("n1")).metered);
	assert(!g.cards.at(card("n8")).metered);
	Graph::Card louder = g.cards.at(card("n5"));
	louder.is_default = true;
	louder.setVolume(0.5f, false);
	assert(louder.detail.contains("50%") && louder.detail.contains("Default"));

	// Inputs stand for all their channels; monitors are last resort.
	assert(g.findPorts("app:App", QString(), true).count() == 3);
	assert(g.findPorts("app:App", QString(), false).isEmpty());
	assert(g.findPorts("n4", QString(), true).count() == 2);
	assert(g.findPorts("n4", "n4i2", false).count() == 1);
	const QList<Graph::Port> outs = g.findPorts("group:fx", QString(), true);
	assert(outs.count() == 1 && outs.first().key == "n7o1");

	const QSet<int> downs = g.trace(card("n2"), true);
	assert(downs == QSet<int>({
		card("n2"), card("n5"), card("group:fx"), card("n4") }));
	const QSet<int> ups = g.trace(card("n4"), false);
	assert(ups.contains(card("app:App")) && !ups.contains(card("n3")));
	assert(g.trace(card("n9"), true).count() == 1);
	assert(g.trace(-1, true).isEmpty());

	return 0;
}
