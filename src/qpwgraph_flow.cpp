// qpwgraph_flow.cpp
//
/****************************************************************************
   Copyright (C) 2021-2026, rncbc aka Rui Nuno Capela. All rights reserved.

   This program is free software; you can redistribute it and/or
   modify it under the terms of the GNU General Public License
   as published by the Free Software Foundation; either version 2
   of the License, or (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License along
   with this program; if not, write to the Free Software Foundation, Inc.,
   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

*****************************************************************************/

#include "qpwgraph_flow.h"

#include <QApplication>
#include <QHelpEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPathStroker>
#include <QScrollBar>
#include <QToolTip>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>


// Color scheme.
static const QColor BackColor   (0x26, 0x26, 0x26);
static const QColor CardColor   (0x33, 0x33, 0x33);
static const QColor SelectColor (0x45, 0x45, 0x45);
static const QColor TileColor   (0x29, 0x29, 0x29);
static const QColor TitleColor  (0xff, 0xff, 0xff);
static const QColor DetailColor (0xc0, 0xc0, 0xc0);
static const QColor InputColor  (0x2b, 0xa8, 0xc4);
static const QColor MixColor    (0xd9, 0x46, 0xe8);
static const QColor OutputColor (0x22, 0xb5, 0x7a);
static const QColor OffPathColor(0x5c, 0x5c, 0x5c);
static const QColor MuteColor   (0xe8, 0x4d, 0x4d);

// Layout metrics.
static const int Margin       = 16;
static const int MinCardWidth = 160;
static const int CardSpacing  = 8;
static const int LoopWidth    = 40;
static const int ControlSize  = 16;


//----------------------------------------------------------------------------
// qpwgraph_flow_graph -- Graph nodes sorted out in signal-flow columns.

qpwgraph_flow_graph::Column qpwgraph_flow_graph::nodeColumn ( const Node& node )
{
	// Both halves of a loopback, filter-chain, etc.
	if (!node.link_group.isEmpty())
		return Mixes;

	if (node.media_class.startsWith("Stream/Output"))
		return Channels;
	if (node.media_class.startsWith("Stream/Input"))
		return Outputs;

	if (node.device && node.media_class.contains("Source"))
		return Channels;
	if (node.device && node.media_class.contains("Sink"))
		return Outputs;
	if (node.media_class.startsWith("Audio/"))
		return Mixes;

	// Plain filters, JACK and MIDI clients.
	bool has_ins = false;
	bool has_outs = false;
	for (const Port& port : node.ports)
		(port.output ? has_outs : has_ins) = true;
	if (has_ins && has_outs)
		return Mixes;

	return (has_outs ? Channels : Outputs);
}


void qpwgraph_flow_graph::Card::setVolume ( float volume, bool muted )
{
	this->volume = volume;
	this->muted = muted;

	detail = (muted ? tr("Muted") : (column == Channels
		? tr("%1%") : tr("Vol %1%")).arg(qRound(100.0f * volume)));
	if (is_default)
		detail += QString(" ") + QChar(0x00b7) + ' ' + tr("Default");
}


qpwgraph_flow_graph qpwgraph_flow_graph::build (
	QList<Node> nodes, const QList<Link>& links )
{
	qpwgraph_flow_graph graph;

	// Hardware goes first, then by name; ids make it stable.
	std::sort(nodes.begin(), nodes.end(),
		[](const Node& n1, const Node& n2) {
			if (n1.device != n2.device)
				return n1.device;
			const QString& s1 = (n1.app.isEmpty() ? n1.name : n1.app);
			const QString& s2 = (n2.app.isEmpty() ? n2.name : n2.app);
			const int diff = s1.compare(s2, Qt::CaseInsensitive);
			return (diff ? diff < 0 : n1.id < n2.id);
		});

	QHash<QString, int> keys;
	QHash<QString, int> ports;

	for (const Node& node : nodes) {
		const Column column = nodeColumn(node);
		const QString key = (node.link_group.isEmpty()
			? node.key : "group:" + node.link_group);
		const QString app = (node.app.isEmpty() ? node.name : node.app);

		Card card;
		card.key = key;
		card.node = node.key;
		card.column = column;
		card.icons = node.icons;
		card.hardware = node.device;
		card.muted = node.muted;
		card.id = node.id;
		card.volume = -1.0f;
		card.metered = node.media_class.startsWith("Audio/")
			|| node.media_class == "Stream/Output/Audio";
		card.device = node.media_class.startsWith("Audio/Sink")
			|| node.media_class.startsWith("Audio/Source");
		card.is_default = card.device && node.is_default;
		card.mix = node.mix;

		if (!node.alias.isEmpty())
			card.title = node.alias;
		else
		if (column == Channels && !node.device)
			card.title = (node.media_name.isEmpty() ? node.name : node.media_name);
		else
		if (column == Outputs && !node.device)
			card.title = app;
		else
			card.title = node.name;

		if (node.volume >= 0.0f)
			card.setVolume(node.volume, node.muted);
		else
			card.detail = node.origin;

		int index = keys.value(key, -1);
		if (index < 0) {
			index = graph.cards.count();
			keys.insert(key, index);
			graph.cards.append(card);
		}
		else // The device-like half names the whole group.
		if (node.media_class.startsWith("Audio/")) {
			card.ports = graph.cards.at(index).ports;
			graph.cards[index] = card;
		}

		graph.cards[index].ports.append(node.ports);
		for (const Port& port : node.ports)
			ports.insert(port.key, index);

		if (column != Channels)
			continue;

		// The owner of the channel: a device or an application.
		const QString input_key = (node.device
			? "device:" + node.key : "app:" + app);
		int input = keys.value(input_key, -1);
		if (input < 0) {
			card.key = input_key;
			card.column = Inputs;
			if (!node.device) {
				card.node.clear();
				card.title = app;
			}
			card.detail = (node.device ? tr("Hardware")
				: node.origin.isEmpty() ? tr("Software") : node.origin);
			card.muted = false;
			card.volume = -1.0f;
			card.metered = false;
			input = graph.cards.count();
			keys.insert(input_key, input);
			graph.cards.append(card);
		}
		graph.edges.append(Edge { input, index, {} });
	}

	QHash<QPair<int, int>, int> edges;
	for (const Link& link : links) {
		const int from = ports.value(link.port1, -1);
		const int to = ports.value(link.port2, -1);
		if (from < 0 || to < 0)
			continue;
		const QPair<int, int> pair(from, to);
		int index = edges.value(pair, -1);
		if (index < 0) {
			index = graph.edges.count();
			edges.insert(pair, index);
			graph.edges.append(Edge { from, to, {} });
		}
		graph.edges[index].links.append(link);
	}

	return graph;
}


int qpwgraph_flow_graph::findCard ( const QString& key ) const
{
	for (int i = 0; i < cards.count(); ++i) {
		if (cards.at(i).key == key)
			return i;
	}

	return -1;
}


QList<qpwgraph_flow_graph::Port> qpwgraph_flow_graph::findPorts (
	const QString& card, const QString& port, bool output ) const
{
	QList<Port> ports;

	const int index = findCard(card);
	if (index < 0)
		return ports;

	// Inputs stand for all their channels.
	if (cards.at(index).column == Inputs) {
		for (const Edge& edge : edges) {
			if (edge.from == index)
				ports.append(cards.at(edge.to).ports);
		}
	}
	else ports = cards.at(index).ports;

	ports.erase(std::remove_if(ports.begin(), ports.end(),
		[&](const Port& p) {
			return p.output != output || (!port.isEmpty() && p.key != port);
		}), ports.end());

	// Monitors only if there is no other signal to take...
	const auto is_monitor = [](const Port& p) { return p.monitor; };
	if (!std::all_of(ports.begin(), ports.end(), is_monitor))
		ports.erase(std::remove_if(
			ports.begin(), ports.end(), is_monitor), ports.end());

	return ports;
}


QSet<int> qpwgraph_flow_graph::trace ( int card, bool downstream ) const
{
	QSet<int> path;
	QList<int> pending;

	if (card >= 0)
		pending.append(card);

	while (!pending.isEmpty()) {
		const int i = pending.takeLast();
		if (path.contains(i))
			continue;
		path.insert(i);
		for (const Edge& edge : edges) {
			if (downstream && edge.from == i)
				pending.append(edge.to);
			else
			if (!downstream && edge.to == i)
				pending.append(edge.from);
		}
	}

	return path;
}


//----------------------------------------------------------------------------
// qpwgraph_flow -- Audio flow view widget.

// Constructor.
qpwgraph_flow::qpwgraph_flow ( QWidget *parent )
	: QAbstractScrollArea(parent), m_step(0),
		m_ports(false), m_zoom(1.0), m_dragging(false)
{
	setFrameShape(QFrame::NoFrame);
	setFocusPolicy(Qt::StrongFocus);
	setAccessibleName(tr("Audio flow"));
}


void qpwgraph_flow::setGraph ( const qpwgraph_flow_graph& graph )
{
	m_graph = graph;

	static const char *fallbacks[] = {
		":/images/flowInput.svg", ":/images/flowChannel.svg",
		":/images/flowMix.svg", ":/images/flowOutput.svg" };

	m_icons.clear();
	for (const qpwgraph_flow_graph::Card& card : m_graph.cards) {
		const bool software = (!card.hardware
			&& card.column != qpwgraph_flow_graph::Mixes);
		QIcon icon;
		if (software) {
			for (const QString& name : card.icons) {
				icon = QIcon::fromTheme(name);
				if (!icon.isNull())
					break;
			}
		}
		if (icon.isNull())
			icon = QIcon(software
				? ":/images/flowApp.svg" : fallbacks[card.column]);
		m_icons.append(icon);
	}

	updateLayout();

	// Selected things might be gone by now...
	bool found = false;
	if (m_selection.isEdge()) {
		const int from = m_graph.findCard(m_selection.card1);
		const int to = m_graph.findCard(m_selection.card2);
		for (const qpwgraph_flow_graph::Edge& edge : m_graph.edges) {
			if (edge.from != from || edge.to != to)
				continue;
			found = m_selection.port1.isEmpty();
			for (const qpwgraph_flow_graph::Link& link : edge.links) {
				if (link.port1 == m_selection.port1
					&& link.port2 == m_selection.port2)
					found = true;
			}
		}
	} else {
		const int i = m_graph.findCard(m_selection.card1);
		found = (i >= 0 && (m_selection.port1.isEmpty()
			|| !portRect(i, m_selection.port1).isNull()));
	}
	if (!found)
		m_selection = Item();
}


const qpwgraph_flow_graph& qpwgraph_flow::graph (void) const
{
	return m_graph;
}


const qpwgraph_flow::Item& qpwgraph_flow::selection (void) const
{
	return m_selection;
}


void qpwgraph_flow::select ( const Item& item )
{
	m_selection = item;

	viewport()->update();

	emit selectionChanged();
}


void qpwgraph_flow::selectCard ( const QString& key )
{
	Item item;
	item.card1 = key;
	select(item);

	const int i = m_graph.findCard(key);
	if (i >= 0) {
		const int top = int(m_zoom * m_rects.at(i).top()) - offset().y();
		const int bottom = int(m_zoom * m_rects.at(i).bottom()) - offset().y();
		QScrollBar *vbar = verticalScrollBar();
		if (top < 0)
			vbar->setValue(vbar->value() + top - Margin);
		else
		if (bottom > viewport()->height())
			vbar->setValue(vbar->value()
				+ bottom - viewport()->height() + Margin);
	}
}


void qpwgraph_flow::setSearchText ( const QString& text )
{
	m_search = text.trimmed();

	viewport()->update();
}


void qpwgraph_flow::setPortsVisible ( bool on )
{
	m_ports = on;

	// Single ports and links are not there to be seen anymore...
	Item item = m_selection;
	item.port1.clear();
	item.port2.clear();
	updateLayout();
	select(item);
}


void qpwgraph_flow::setZoom ( qreal zoom )
{
	m_zoom = qBound(0.1, zoom, 1.9);

	updateLayout();

	emit zoomChanged();
}


qreal qpwgraph_flow::zoom (void) const
{
	return m_zoom;
}


// Columns always fit in width (if ever possible), so mind the height only.
void qpwgraph_flow::zoomFit (void)
{
	setZoom(1.0);

	setZoom(qMin(qreal(viewport()->height()) / qreal(m_size.height()),
		qMin(1.0, qreal(viewport()->width()) / qreal(m_size.width()))));
}


QString qpwgraph_flow::legend (void)
{
	const QString item("<font color=\"%1\"><b>%2</b></font>&nbsp; %3");
	const QString line(2, QChar(0x2501));

	return QStringList({
		item.arg(InputColor.name(), line, tr("Input to channel")),
		item.arg(MixColor.name(), line, tr("Channel to mix")),
		item.arg(OutputColor.name(), line, tr("To output")),
		item.arg(DetailColor.name(), "- - -", tr("Muted")),
		item.arg(OffPathColor.name(), line, tr("Not in path"))
	}).join("&nbsp;&nbsp;&nbsp;&nbsp; ");
}


QPoint qpwgraph_flow::offset (void) const
{
	return QPoint(horizontalScrollBar()->value(), verticalScrollBar()->value());
}


QPointF qpwgraph_flow::toLayout ( const QPoint& pos ) const
{
	return QPointF(pos + offset()) / m_zoom;
}


int qpwgraph_flow::headerHeight (void) const
{
	return 2 * fontMetrics().height() + 12;
}


int qpwgraph_flow::portHeight (void) const
{
	return fontMetrics().height() + 4;
}


// Where a port gets shown: inputs on left, outputs on the right.
QRect qpwgraph_flow::portRect ( int card, const QString& port ) const
{
	const QRect& rect = m_rects.at(card);
	int rows[2] = { 0, 0 };

	for (const qpwgraph_flow_graph::Port& p : m_graph.cards.at(card).ports) {
		const int row = rows[p.output]++;
		if (p.key == port) {
			const int w2 = rect.width() / 2;
			return QRect(rect.left() + (p.output ? w2 : 0),
				rect.top() + headerHeight() + controlHeight(card)
					+ row * portHeight(),
				w2, portHeight());
		}
	}

	return QRect();
}


int qpwgraph_flow::controlHeight ( int card ) const
{
	return (m_graph.cards.at(card).volume < 0.0f ? 0 : ControlSize + 6);
}


QRect qpwgraph_flow::muteRect ( int card ) const
{
	if (m_graph.cards.at(card).volume < 0.0f)
		return QRect();

	const QRect& rect = m_rects.at(card);
	return QRect(rect.left() + 12, rect.top() + headerHeight(),
		ControlSize, ControlSize);
}


QRect qpwgraph_flow::sliderRect ( int card ) const
{
	const QRect& rect = muteRect(card);
	if (rect.isNull())
		return QRect();

	return QRect(rect.right() + 14, rect.top(),
		m_rects.at(card).right() - rect.right() - 28, ControlSize);
}


void qpwgraph_flow::setLevel ( uint node_id, float peak )
{
	// Same scale as volume...
	const float old_level = m_levels.value(node_id, 0.0f);
	float level = qMax(qMin(1.0f, ::cbrtf(peak)), 0.85f * old_level);
	if (level < 0.02f)
		level = 0.0f;
	if (level == old_level)
		return;

	m_levels.insert(node_id, level);

	for (int i = 0; i < m_graph.cards.count(); ++i) {
		const qpwgraph_flow_graph::Card& card = m_graph.cards.at(i);
		if (card.metered && card.id == node_id) {
			const QRectF rect(sliderRect(i));
			viewport()->update(QRectF(m_zoom * rect.topLeft() - offset(),
				m_zoom * rect.size()).toAlignedRect());
		}
	}
}


void qpwgraph_flow::changeVolume ( int card, float volume, bool muted )
{
	if (card < 0 || m_graph.cards.at(card).volume < 0.0f)
		return;

	m_graph.cards[card].setVolume(volume, muted);

	viewport()->update();

	emit volumeRequested(m_graph.cards.at(card).id, volume, muted);
}


void qpwgraph_flow::dragVolume ( const QPoint& pos )
{
	const int i = m_graph.findCard(m_volume_drag);
	if (i < 0)
		return;

	const QRect& rect = sliderRect(i);
	if (rect.isNull())
		return;

	const float volume = qBound(0.0f,
		float((toLayout(pos).x() - rect.left()) / rect.width()), 1.0f);
	changeVolume(i, volume, m_graph.cards.at(i).muted);
}


qpwgraph_flow::Item qpwgraph_flow::itemAt ( const QPoint& pos ) const
{
	const QPointF pos2 = toLayout(pos);

	Item item;

	for (int i = 0; i < m_rects.count(); ++i) {
		if (!m_rects.at(i).contains(pos2.toPoint()))
			continue;
		const qpwgraph_flow_graph::Card& card = m_graph.cards.at(i);
		item.card1 = card.key;
		if (m_ports && card.column != qpwgraph_flow_graph::Inputs) {
			for (const qpwgraph_flow_graph::Port& port : card.ports) {
				if (portRect(i, port.key).contains(pos2.toPoint()))
					item.port1 = port.key;
			}
		}
		return item;
	}

	QPainterPathStroker stroker;
	stroker.setWidth(8);
	for (const qpwgraph_flow_graph::Edge& edge : m_graph.edges) {
		if (m_ports && !edge.links.isEmpty()) {
			for (const qpwgraph_flow_graph::Link& link : edge.links) {
				if (stroker.createStroke(
						edgePath(edge.from, edge.to, &link)).contains(pos2)) {
					item.port1 = link.port1;
					item.port2 = link.port2;
					break;
				}
			}
			if (item.port1.isEmpty())
				continue;
		}
		else
		if (!stroker.createStroke(edgePath(edge.from, edge.to)).contains(pos2))
			continue;
		item.card1 = m_graph.cards.at(edge.from).key;
		item.card2 = m_graph.cards.at(edge.to).key;
		return item;
	}

	return item;
}


// Lay cards out in columns, below the page and column headings.
void qpwgraph_flow::updateLayout (void)
{
	const int line = fontMetrics().height();
	const int top = 6 * line + 36;

	// Same card-to-gap proportion all over.
	const int inner_width
		= int(viewport()->width() / m_zoom) - 2 * Margin - LoopWidth;
	const int card_width = qMax(MinCardWidth, int(inner_width / 5.1));
	m_step = qMax(int(1.37 * MinCardWidth),
		(inner_width - card_width) / (qpwgraph_flow_graph::NumColumns - 1));

	int bottoms[qpwgraph_flow_graph::NumColumns];
	std::fill(std::begin(bottoms), std::end(bottoms), top);

	m_rects.clear();
	for (int i = 0; i < m_graph.cards.count(); ++i) {
		const qpwgraph_flow_graph::Card& card = m_graph.cards.at(i);
		int height = headerHeight() + controlHeight(i);
		if (m_ports && card.column != qpwgraph_flow_graph::Inputs) {
			const int nports = card.ports.count();
			const int nouts = std::count_if(card.ports.begin(), card.ports.end(),
				[](const qpwgraph_flow_graph::Port& port) { return port.output; });
			height += qMax(nouts, nports - nouts) * portHeight() + 4;
		}
		int& bottom = bottoms[card.column];
		m_rects.append(QRect(
			Margin + card.column * m_step, bottom, card_width, height));
		bottom += height + CardSpacing;
	}

	m_size = QSize(2 * Margin + LoopWidth + card_width
		+ (qpwgraph_flow_graph::NumColumns - 1) * m_step,
		*std::max_element(std::begin(bottoms), std::end(bottoms)) + Margin);

	const QSize size = m_size * m_zoom;
	const QSize page = viewport()->size();
	horizontalScrollBar()->setRange(0, qMax(0, size.width() - page.width()));
	horizontalScrollBar()->setPageStep(page.width());
	verticalScrollBar()->setRange(0, qMax(0, size.height() - page.height()));
	verticalScrollBar()->setPageStep(page.height());
	verticalScrollBar()->setSingleStep(headerHeight() / 2);

	viewport()->update();
}


QPainterPath qpwgraph_flow::edgePath (
	int from, int to, const qpwgraph_flow_graph::Link *link ) const
{
	const QRect& rect1 = m_rects.at(from);
	const QRect& rect2 = m_rects.at(to);

	qreal y1 = rect1.top() + headerHeight() / 2;
	qreal y2 = rect2.top() + headerHeight() / 2;
	if (link) {
		y1 = portRect(from, link->port1).center().y();
		y2 = portRect(to, link->port2).center().y();
	}
	else
	if (from == to) {
		y1 -= 10;
		y2 += 10;
	}

	const QPointF pos1(rect1.right() + 1, y1);

	QPainterPath path(pos1);
	if (rect2.left() > rect1.right()) {
		const QPointF pos2(rect2.left(), y2);
		const QPointF d(0.5 * (pos2.x() - pos1.x()), 0.0);
		path.cubicTo(pos1 + d, pos2 - d, pos2);
	} else {
		// Same column or backwards: loop around the right side.
		const QPointF pos2(rect2.right() + 1, y2);
		const QPointF d(LoopWidth, 0.0);
		path.cubicTo(pos1 + d, pos2 + d, pos2);
	}

	return path;
}


void qpwgraph_flow::paintEvent ( QPaintEvent *event )
{
	QPainter painter(viewport());
	painter.setRenderHint(QPainter::Antialiasing);
	painter.setRenderHint(QPainter::SmoothPixmapTransform);
	painter.fillRect(viewport()->rect(), BackColor);
	painter.translate(-offset());
	painter.scale(m_zoom, m_zoom);

	const int line = fontMetrics().height();

	QFont bold_font = font();
	bold_font.setBold(true);
	QFont page_font = bold_font;
	page_font.setPointSizeF(1.6 * font().pointSizeF());

	// Page headings...
	painter.setPen(TitleColor);
	painter.setFont(page_font);
	painter.drawText(Margin, 2 * line, tr("Audio flow"));
	painter.setPen(DetailColor);
	painter.setFont(font());
	painter.drawText(Margin, 3 * line + 6, m_graph.cards.isEmpty()
		? tr("Nothing to show here")
		: tr("Click any element to trace its signal path, "
			"drag from one to another to connect"));

	if (m_graph.cards.isEmpty())
		return;

	// Column headings...
	const struct { QString title; const char *icon; } columns[] = {
		{ tr("INPUTS"),   ":/images/flowInput.svg"   },
		{ tr("CHANNELS"), ":/images/flowChannel.svg" },
		{ tr("MIXES"),    ":/images/flowMix.svg"     },
		{ tr("OUTPUTS"),  ":/images/flowOutput.svg"  } };
	const int card_width = m_rects.first().width();
	painter.setFont(bold_font);
	for (int i = 0; i < qpwgraph_flow_graph::NumColumns; ++i) {
		const int width
			= painter.fontMetrics().horizontalAdvance(columns[i].title) + 40;
		const QRect rect(Margin + i * m_step + (card_width - width) / 2,
			4 * line + 12, width, line + 8);
		painter.setPen(Qt::NoPen);
		painter.setBrush(CardColor);
		painter.drawRoundedRect(rect, 4, 4);
		QIcon(columns[i].icon).paint(&painter,
			QRect(rect.left() + 8, rect.center().y() - 7, 16, 16));
		painter.setPen(DetailColor);
		painter.drawText(rect.adjusted(30, 0, 0, 0),
			Qt::AlignVCenter | Qt::AlignLeft, columns[i].title);
	}

	// Trace the selected path...
	const int from = m_graph.findCard(m_selection.card1);
	const int to = (m_selection.isEdge()
		? m_graph.findCard(m_selection.card2) : from);
	const bool tracing = (from >= 0 && to >= 0);
	const QSet<int> ups = m_graph.trace(from, false);
	const QSet<int> downs = m_graph.trace(to, true);

	// Edges, the ones not in path go first (below)...
	painter.setBrush(Qt::NoBrush);
	for (const bool in_path : { false, true }) {
		for (const qpwgraph_flow_graph::Edge& edge : m_graph.edges) {
			const bool selected = m_selection.isEdge()
				&& edge.from == from && edge.to == to;
			const bool on = !tracing || selected
				|| (ups.contains(edge.from) && ups.contains(edge.to))
				|| (downs.contains(edge.from) && downs.contains(edge.to));
			if (on != in_path)
				continue;
			const qpwgraph_flow_graph::Card& card1 = m_graph.cards.at(edge.from);
			const qpwgraph_flow_graph::Card& card2 = m_graph.cards.at(edge.to);
			QColor color = MixColor;
			if (!on)
				color = OffPathColor;
			else
			if (card1.column == qpwgraph_flow_graph::Inputs)
				color = InputColor;
			else
			if (card2.column == qpwgraph_flow_graph::Outputs)
				color = OutputColor;
			const Qt::PenStyle style = (card1.muted || card2.muted
				? Qt::DashLine : Qt::SolidLine);
			if (m_ports && !edge.links.isEmpty()) {
				for (const qpwgraph_flow_graph::Link& link : edge.links) {
					const bool picked = selected
						&& (m_selection.port1.isEmpty()
							|| (m_selection.port1 == link.port1
								&& m_selection.port2 == link.port2));
					color.setAlpha(link.dimmed ? 80 : 255);
					painter.setPen(QPen(color, picked ? 4 : 2, style));
					painter.drawPath(edgePath(edge.from, edge.to, &link));
				}
			} else {
				// Dimmed when none is pinned to the current patchbay.
				const bool dimmed = !edge.links.isEmpty()
					&& std::all_of(edge.links.begin(), edge.links.end(),
						[](const qpwgraph_flow_graph::Link& link)
							{ return link.dimmed; });
				color.setAlpha(dimmed ? 80 : 255);
				painter.setPen(QPen(color, selected ? 4 : 2, style));
				painter.drawPath(edgePath(edge.from, edge.to));
			}
		}
	}

	// Where a dragged connection may be dropped...
	Item target;
	bool droppable = false;
	if (m_dragging) {
		QStringList outs, ins;
		target = itemAt(m_drag_pos2);
		droppable = dragPorts(target, outs, ins);
	}

	// Cards...
	for (int i = 0; i < m_graph.cards.count(); ++i) {
		const qpwgraph_flow_graph::Card& card = m_graph.cards.at(i);
		const QRect& rect = m_rects.at(i);
		// Level meters are the only ones to update most of the time...
		if (!event->region().intersects(QRectF(
				m_zoom * QRectF(rect).topLeft() - offset(),
				m_zoom * QRectF(rect).size()).toAlignedRect().adjusted(-8, -8, 8, 8)))
			continue;
		const bool on = (!tracing || ups.contains(i) || downs.contains(i))
			&& (m_search.isEmpty()
				|| card.title.contains(m_search, Qt::CaseInsensitive));
		const bool selected = (tracing && (i == from || i == to))
			|| (droppable && card.key == target.card1);
		painter.setPen(selected ? QPen(InputColor, 1) : QPen(Qt::NoPen));
		painter.setBrush(selected ? SelectColor : CardColor);
		painter.drawRoundedRect(rect, 4, 4);
		painter.setOpacity(on ? 1.0 : 0.4);
		const QRect header(rect.topLeft(), QSize(rect.width(), headerHeight()));
		const int size = qMin(28, header.height() - 8);
		const QRect tile(header.left() + 6,
			header.center().y() - size / 2, size, size);
		painter.setPen(Qt::NoPen);
		painter.setBrush(TileColor);
		painter.drawRoundedRect(tile, 4, 4);
		m_icons.at(i).paint(&painter, tile.adjusted(4, 4, -4, -4));
		const QRect text_rect = header.adjusted(size + 14, 6, -6, -6);
		painter.setPen(TitleColor);
		painter.setFont(bold_font);
		painter.drawText(text_rect, Qt::AlignLeft | (card.detail.isEmpty()
			? Qt::AlignVCenter : Qt::AlignTop),
			painter.fontMetrics().elidedText(card.title.simplified(),
				Qt::ElideRight, text_rect.width()));
		painter.setPen(DetailColor);
		painter.setFont(font());
		painter.drawText(text_rect, Qt::AlignLeft | Qt::AlignBottom,
			painter.fontMetrics().elidedText(
				card.detail, Qt::ElideRight, text_rect.width()));
		if (card.volume >= 0.0f) {
			const QRect& mute_rect = muteRect(i);
			QIcon(card.hardware && card.column == qpwgraph_flow_graph::Channels
				? ":/images/flowInput.svg" : ":/images/flowOutput.svg")
				.paint(&painter, mute_rect);
			if (card.muted) {
				painter.setPen(QPen(MuteColor, 2));
				painter.drawLine(mute_rect.topLeft(), mute_rect.bottomRight());
			}
			// Volume slider goes above, peak level meter below...
			const QRectF slider_rect(sliderRect(i));
			const qreal x = slider_rect.left()
				+ slider_rect.width() * qMin(1.0f, card.volume);
			QRectF bar(slider_rect.left(), slider_rect.top() + 4,
				slider_rect.width(), 4);
			painter.setPen(Qt::NoPen);
			painter.setBrush(TileColor);
			painter.drawRoundedRect(bar, 2, 2);
			if (card.metered)
				painter.drawRect(bar.translated(0, 8).adjusted(0, 0, 0, -1));
			const QPointF handle(x, bar.center().y());
			bar.setRight(x);
			painter.setBrush(card.muted ? OffPathColor : InputColor);
			painter.drawRoundedRect(bar, 2, 2);
			painter.setBrush(card.muted ? DetailColor : TitleColor);
			painter.drawEllipse(handle, 5, 5);
			const float level = (card.metered ? m_levels.value(card.id) : 0.0f);
			if (level > 0.0f) {
				painter.setBrush(level > 0.97f ? MuteColor : OutputColor);
				painter.drawRect(QRectF(slider_rect.left(), slider_rect.top() + 12,
					slider_rect.width() * level, 3));
			}
			painter.setPen(DetailColor);
		}
		if (m_ports && card.column != qpwgraph_flow_graph::Inputs) {
			for (const qpwgraph_flow_graph::Port& port : card.ports) {
				const QRect port_rect = portRect(i, port.key);
				const bool picked = (port.key == m_selection.port1
					|| port.key == m_selection.port2
					|| (droppable && port.key == target.port1));
				if (picked) {
					painter.setPen(Qt::NoPen);
					painter.setBrush(InputColor.darker(160));
					painter.drawRect(port_rect.adjusted(1, 0, -1, 0));
				}
				painter.setPen(Qt::NoPen);
				painter.setBrush(port.color.lighter(180));
				painter.drawEllipse(QPointF(
					port.output ? rect.right() : rect.left(),
					port_rect.center().y()), 4, 4);
				painter.setPen(picked ? TitleColor : DetailColor);
				const QRect name_rect = port_rect.adjusted(8, 0, -8, 0);
				painter.drawText(name_rect, Qt::AlignVCenter
					| (port.output ? Qt::AlignRight : Qt::AlignLeft),
					painter.fontMetrics().elidedText(port.name,
						Qt::ElideRight, name_rect.width()));
			}
		}
		painter.setOpacity(1.0);
	}

	// New connection being dragged...
	if (m_dragging) {
		painter.setPen(QPen(droppable ? OutputColor : TitleColor, 2, Qt::DashLine));
		painter.drawLine(toLayout(m_drag_pos1), toLayout(m_drag_pos2));
	}
}


void qpwgraph_flow::resizeEvent ( QResizeEvent *event )
{
	QAbstractScrollArea::resizeEvent(event);

	updateLayout();
}


void qpwgraph_flow::mousePressEvent ( QMouseEvent *event )
{
	m_drag = Item();
	m_dragging = false;
	m_volume_drag.clear();

	if (event->button() != Qt::LeftButton)
		return;

	const QPoint& pos = toLayout(event->pos()).toPoint();
	for (int i = 0; i < m_rects.count(); ++i) {
		const qpwgraph_flow_graph::Card& card = m_graph.cards.at(i);
		if (muteRect(i).adjusted(-4, -4, 4, 4).contains(pos)) {
			changeVolume(i, card.volume, !card.muted);
			return;
		}
		if (sliderRect(i).adjusted(-6, -2, 6, 2).contains(pos)) {
			m_volume_drag = card.key;
			dragVolume(event->pos());
			return;
		}
	}

	const Item item = itemAt(event->pos());
	select(item);

	if (!item.isEmpty() && !item.isEdge()) {
		m_drag = item;
		m_drag_pos1 = event->pos();
	}
}


void qpwgraph_flow::mouseMoveEvent ( QMouseEvent *event )
{
	if (!m_volume_drag.isEmpty())
		dragVolume(event->pos());

	if (m_drag.isEmpty())
		return;

	m_drag_pos2 = event->pos();
	if ((m_drag_pos2 - m_drag_pos1).manhattanLength()
			>= QApplication::startDragDistance())
		m_dragging = true;

	viewport()->update();
}


void qpwgraph_flow::mouseReleaseEvent ( QMouseEvent *event )
{
	QStringList outs, ins;
	const bool connecting = (m_dragging && event->button() == Qt::LeftButton
		&& dragPorts(itemAt(event->pos()), outs, ins));

	m_drag = Item();
	m_dragging = false;
	m_volume_drag.clear();

	viewport()->update();

	if (connecting)
		emit connectRequested(outs, ins);
}


bool qpwgraph_flow::dragPorts (
	const Item& target, QStringList& outs, QStringList& ins ) const
{
	if (target.isEmpty() || target.isEdge())
		return false;

	// Must be explicit about connecting something to itself.
	if (target.card1 == m_drag.card1
		&& (target.port1.isEmpty() || m_drag.port1.isEmpty()))
		return false;

	// Either way will do, forward first...
	for (const bool forward : { true, false }) {
		const Item& from = (forward ? m_drag : target);
		const Item& to = (forward ? target : m_drag);
		QSet<uint> types;
		outs.clear();
		ins.clear();
		for (const auto& port : m_graph.findPorts(from.card1, from.port1, true)) {
			types.insert(port.type);
			outs.append(port.key);
		}
		for (const auto& port : m_graph.findPorts(to.card1, to.port1, false)) {
			if (types.contains(port.type))
				ins.append(port.key);
		}
		if (!ins.isEmpty())
			return true;
	}

	return false;
}


void qpwgraph_flow::wheelEvent ( QWheelEvent *event )
{
	if (event->modifiers() & Qt::ControlModifier)
		setZoom(m_zoom + qreal(event->angleDelta().y()) / 1200.0);
	else
		QAbstractScrollArea::wheelEvent(event);
}


void qpwgraph_flow::keyPressEvent ( QKeyEvent *event )
{
	const int count = m_graph.cards.count();
	const int i = m_graph.findCard(m_selection.card1);

	switch (event->key()) {
	case Qt::Key_Escape:
		m_drag = Item();
		m_dragging = false;
		selectCard(QString());
		break;
	case Qt::Key_Down:
	case Qt::Key_Up: {
		if (count < 1)
			break;
		// Walk by column, top to bottom...
		QList<int> order;
		for (int j = 0; j < count; ++j)
			order.append(j);
		std::stable_sort(order.begin(), order.end(), [this](int a, int b)
			{ return m_graph.cards.at(a).column < m_graph.cards.at(b).column; });
		const bool down = (event->key() == Qt::Key_Down);
		const int next = (i < 0 ? (down ? 0 : count - 1)
			: (order.indexOf(i) + (down ? 1 : count - 1)) % count);
		selectCard(m_graph.cards.at(order.at(next)).key);
		break;
	}
	case Qt::Key_Left:
	case Qt::Key_Right:
	case Qt::Key_M:
		if (i >= 0 && !m_selection.isEdge()
			&& m_graph.cards.at(i).volume >= 0.0f) {
			const qpwgraph_flow_graph::Card& card = m_graph.cards.at(i);
			if (event->key() == Qt::Key_M)
				changeVolume(i, card.volume, !card.muted);
			else
			if (event->key() == Qt::Key_Left)
				changeVolume(i, qMax(0.0f, card.volume - 0.05f), card.muted);
			else // Leave louder ones alone.
				changeVolume(i, qMax(card.volume,
					qMin(1.0f, card.volume + 0.05f)), card.muted);
			break;
		}
		QAbstractScrollArea::keyPressEvent(event);
		break;
	default:
		QAbstractScrollArea::keyPressEvent(event);
		break;
	}
}


bool qpwgraph_flow::viewportEvent ( QEvent *event )
{
	if (event->type() == QEvent::ToolTip) {
		QHelpEvent *help_event = static_cast<QHelpEvent *> (event);
		const int i = m_graph.findCard(itemAt(help_event->pos()).card1);
		if (i >= 0 && !itemAt(help_event->pos()).isEdge()) {
			const qpwgraph_flow_graph::Card& card = m_graph.cards.at(i);
			QToolTip::showText(help_event->globalPos(),
				card.title + '\n' + card.detail, viewport());
		}
		else QToolTip::hideText();
		return true;
	}

	return QAbstractScrollArea::viewportEvent(event);
}


// end of qpwgraph_flow.cpp
