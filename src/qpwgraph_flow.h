// qpwgraph_flow.h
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

#ifndef __qpwgraph_flow_h
#define __qpwgraph_flow_h

#include <QAbstractScrollArea>
#include <QCoreApplication>

#include <QColor>
#include <QHash>
#include <QIcon>
#include <QList>
#include <QPainterPath>
#include <QSet>
#include <QStringList>


//----------------------------------------------------------------------------
// qpwgraph_flow_graph -- Graph nodes sorted out in signal-flow columns.

struct qpwgraph_flow_graph
{
	Q_DECLARE_TR_FUNCTIONS(qpwgraph_flow_graph)

public:

	enum Column { Inputs = 0, Channels, Mixes, Outputs, NumColumns };

	struct Port
	{
		QString key;
		QString name;
		bool output = false;
		bool monitor = false;
		uint type = 0;
		QColor color;
	};

	// What comes in: nodes and port-to-port links.
	struct Node
	{
		QString key;
		uint id = 0;
		QString name;
		QString alias;
		QString app;
		QString media_name;
		QString media_class;
		QString link_group;
		QString origin;
		QStringList icons;
		bool device = false;
		bool muted = false;
		bool is_default = false;
		bool mix = false; // one of our own.
		float volume = -1.0f; // cubic scale; negative if unknown.
		QList<Port> ports;
	};

	struct Link
	{
		QString port1;
		QString port2;
		bool dimmed = false;
	};

	// What comes out: cards and edges (between card indexes).
	struct Card
	{
		QString key;
		QString node; // key of the node to rename, if any.
		uint id; // to control the node, if any.
		Column column;
		QString title;
		QString detail;
		QStringList icons;
		bool hardware;
		bool muted;
		float volume; // negative if there's none to control.
		bool metered;
		bool device; // may be the default one.
		bool is_default;
		bool mix;
		QList<Port> ports;

		void setVolume(float volume, bool muted);
	};

	struct Edge
	{
		int from;
		int to;
		QList<Link> links; // none from inputs to channels.
	};

	QList<Card> cards;
	QList<Edge> edges;

	static Column nodeColumn(const Node& node);

	static qpwgraph_flow_graph build(
		QList<Node> nodes, const QList<Link>& links);

	int findCard(const QString& key) const;

	// Ports to connect from/to a card, or just the given one.
	QList<Port> findPorts(
		const QString& card, const QString& port, bool output) const;

	// All cards reachable from a given one, itself included.
	QSet<int> trace(int card, bool downstream) const;
};


//----------------------------------------------------------------------------
// qpwgraph_flow -- Audio flow view widget.

class qpwgraph_flow : public QAbstractScrollArea
{
	Q_OBJECT

public:

	// Constructor.
	qpwgraph_flow(QWidget *parent = nullptr);

	void setGraph(const qpwgraph_flow_graph& graph);
	const qpwgraph_flow_graph& graph() const;

	// Something to select: a card, a port or an edge.
	struct Item
	{
		QString card1, port1;
		QString card2, port2; // edges only.

		bool isEdge() const { return !card2.isEmpty(); }
		bool isEmpty() const { return card1.isEmpty(); }
	};

	const Item& selection() const;
	Item itemAt(const QPoint& pos) const;
	void select(const Item& item);

	// Trace the signal path of a card (none if key is empty).
	void selectCard(const QString& key);

	// Highlight matching cards only.
	void setSearchText(const QString& text);

	void setPortsVisible(bool on);

	// Zooming methods.
	void setZoom(qreal zoom);
	qreal zoom() const;
	void zoomFit();

	// Show the peak level of a node, falling slowly.
	void setLevel(uint node_id, float peak);

	// Change the volume of a card, as if by hand.
	void changeVolume(int card, float volume, bool muted);

	// Color legend (rich-text).
	static QString legend();

signals:

	void selectionChanged();
	void zoomChanged();

	// Port keys, from outputs to inputs.
	void connectRequested(const QStringList& outs, const QStringList& ins);

	void volumeRequested(uint node_id, float volume, bool muted);

protected:

	void paintEvent(QPaintEvent *event) override;
	void resizeEvent(QResizeEvent *event) override;
	void mousePressEvent(QMouseEvent *event) override;
	void mouseMoveEvent(QMouseEvent *event) override;
	void mouseReleaseEvent(QMouseEvent *event) override;
	void wheelEvent(QWheelEvent *event) override;
	void keyPressEvent(QKeyEvent *event) override;
	bool viewportEvent(QEvent *event) override;

	void updateLayout();

	int headerHeight() const;
	int portHeight() const;

	QPoint offset() const;
	QPointF toLayout(const QPoint& pos) const;

	QRect portRect(int card, const QString& port) const;

	// Volume controls, below the card heading.
	int controlHeight(int card) const;
	QRect muteRect(int card) const;
	QRect sliderRect(int card) const;

	void dragVolume(const QPoint& pos);

	QPainterPath edgePath(int from, int to,
		const qpwgraph_flow_graph::Link *link = nullptr) const;

	// Get which way a dragged connection goes, if at all possible.
	bool dragPorts(const Item& target, QStringList& outs, QStringList& ins) const;

private:

	qpwgraph_flow_graph m_graph;

	QList<QIcon> m_icons;
	QList<QRect> m_rects;
	QSize m_size;
	int m_step;

	Item m_selection;
	QString m_search;
	bool m_ports;
	qreal m_zoom;

	QHash<uint, float> m_levels;

	// Dragging a volume slider.
	QString m_volume_drag;

	// Dragging a new connection.
	Item m_drag;
	QPoint m_drag_pos1;
	QPoint m_drag_pos2;
	bool m_dragging;
};


#endif	// __qpwgraph_flow_h

// end of qpwgraph_flow.h
