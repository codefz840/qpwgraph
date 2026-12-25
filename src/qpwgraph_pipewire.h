// qpwgraph_pipewire.h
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

#ifndef __qpwgraph_pipewire_h
#define __qpwgraph_pipewire_h

#include "config.h"
#include "qpwgraph_sect.h"
#include "qpwgraph_flow.h"

#include <QHash>

#include <QHash>
#include <QMutex>
#include <QSet>


//----------------------------------------------------------------------------
// qpwgraph_pipewire -- PipeWire graph driver

class qpwgraph_pipewire : public qpwgraph_sect
{
	Q_OBJECT

public:

	// Constructor.
	qpwgraph_pipewire(qpwgraph_canvas *canvas);

	// Destructor.
	~qpwgraph_pipewire();

	// Client methods.
	bool open();
	void close();

	// Callback notifiers.
	void changedNotify();

	// PipeWire port (dis)connection.
	void connectPorts(qpwgraph_port *port1, qpwgraph_port *port2, bool is_connect);

	// PipeWire graph updaters.
	void updateItems();
	void clearItems();

	// Node details for the audio flow view.
	void flowNode(uint node_id,
		qpwgraph_flow_graph::Node& node2, QSet<uint>& monitors) const;

	// Node volume (cubic scale) and mute control.
	void setNodeVolume(uint node_id, float volume, bool muted);

	// Make it the default audio output or input device.
	void setDefaultNode(uint node_id);

	// Virtual mixes, kept for the next time PipeWire starts;
	// return an error message, if any.
	QString createMix(const QString& name);
	QString destroyMix(uint node_id);

	// Peak level metering, for the given nodes only.
	void setMeters(const QSet<uint>& node_ids);
	float meterLevel(uint node_id) const;

	// Node status and timing, as of the last processing cycle.
	struct Stats
	{
		uint id = 0;
		uint driver_id = 0; // zero if not running.
		QString name;
		QString state;
		QString format;
		int quantum = 0;
		int rate = 0;
		double wait = 0.0; // microseconds.
		double busy = 0.0;
		int xruns = -1; // negative if unknown.
	};

	QList<Stats> stats() const;

	// Ask for timing information, only while needed.
	void setProfiling(bool on);

	// PipeWire run-time settings (eg. "clock.force-rate").
	QString setting(const QString& key) const;
	void setSetting(const QString& key, const QString& value);

	// Special port-type colors defaults.
	static void resetPortTypeColors(qpwgraph_canvas *canvas);

	// PipeWire node type inquirer.
	static bool isNodeType(uint node_type);
	// PipeWire node type.
	static uint nodeType();

	// PipeWire port type(s) inquirer.
	static bool isPortType(uint port_type);
	// PipeWire port types.
	static uint audioPortType();
	static uint midiPortType();
	static uint midi2PortType();
	static uint videoPortType();
	static uint otherPortType();

	// Node/port renaming method (virtual override).
	void renameItem(qpwgraph_item *item, const QString& name);

	// PipeWire client data struct access.
	//
	struct Data;
	struct Proxy;
	struct Object;
	struct Node;
	struct Port;
	struct Link;
	struct Device;
	struct Metadata;
	struct Meter;

	Data *data() const;

	// Object methods...
	Object *findObject(uint id) const;
	void addObject(uint id, Object *object);
	void removeObject(uint id);
	void clearObjects();

	void addObjectEx(uint id, Object *object);
	void removeObjectEx(uint id);

	// Node methods....
	Node *findNode(uint node_id) const;
	Node *createNode(
		uint node_id,
		const QString& node_name,
		const QString& node_nick,
		qpwgraph_item::Mode node_mode,
		uint node_type);
	void destroyNode(Node *node);

	// Port methods....
	Port *findPort(uint port_id) const;
	Port *createPort(
		uint port_id,
		uint node_id,
		const QString& port_name,
		qpwgraph_item::Mode port_mode,
		uint port_type,
		uint port_flags);
	void destroyPort(Port *port);

	// Link methods....
	Link *findLink(uint link_id) const;
	Link *createLink(uint link_id, uint port1_id, uint port2_id);
	void destroyLink(Link *link);

	// Remote name accessors.
	void setRemoteName(const QString& remote_name);
	const QString& remoteName() const;

signals:

	void changed();

public slots:

	void reset();

protected:

	// PipeWire node:port finder and creator if not existing.
	bool findNodePort(
		uint node_id, uint port_id, qpwgraph_item::Mode port_mode,
		qpwgraph_node **node, qpwgraph_port **port, bool add_new);

	// Special node finder...
	qpwgraph_node *findNode(uint node_id, qpwgraph_item::Mode node_mode) const;

private:

	// PipeWire client impl.
	Data *m_data;

	// PipeWire object database.
	QHash<uint, Object *> m_objectids;
	QList<Object *> m_objects;

	// Peak level meters, by node id.
	QHash<uint, Meter *> m_meters;

	qpwgraph_node::NodeIds m_recycled_nodes;
	qpwgraph_port::PortIds m_recycled_ports;

	// Callback sanity mutex.
	QMutex m_mutex1;
	QMutex m_mutex2;

	// PipeWire remote daemon name.
	QString m_remote_name;
};


#endif	// __qpwgraph_pipewire_h

// end of qpwgraph_pipewire.h
