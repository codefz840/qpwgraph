// qpwgraph_pipewire.cpp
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

#include "qpwgraph_pipewire.h"

#include "qpwgraph_canvas.h"
#include "qpwgraph_connect.h"

#include <pipewire/pipewire.h>
#include <pipewire/impl.h>
#include <pipewire/extensions/metadata.h>
#include <pipewire/extensions/profiler.h>

#include <spa/debug/types.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/audio/type-info.h>
#include <spa/param/param.h>
#include <spa/param/profiler.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/builder.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/video/type-info.h>
#include <spa/pod/iter.h>

#include <QMutexLocker>
#include <QMultiHash>
#include <QElapsedTimer>
#include <QTimer>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUuid>

#include <algorithm>
#include <atomic>
#include <cmath>


// Default port types...
#define DEFAULT_AUDIO_TYPE "32 bit float mono audio"
#define DEFAULT_MIDI_TYPE  "8 bit raw midi"
#define DEFAULT_MIDI2_TYPE "32 bit raw UMP"
#define DEFAULT_VIDEO_TYPE "32 bit float RGBA video"

// Our own metering streams, never shown on the graph.
#define METER_NODE_NAME "qpwgraph.meter"

// Node property that tells our own virtual mixes.
#define MIX_NODE_KEY "qpwgraph.mix"


//----------------------------------------------------------------------------
// qpwgraph_pipewire icon cache.


static
QIcon qpwgraph_icon ( const QString& name )
{
	static QHash<QString, QIcon> icon_cache;

	QIcon icon = icon_cache.value(name);
	if (icon.isNull() && !name.isEmpty() && name != "node") {
		if (name.at(0) == ':')
			icon = QIcon(name);
		else
			icon = QIcon::fromTheme(name);
		if (!icon.isNull())
			icon_cache.insert(name, icon);
	}

	return icon;
}


//----------------------------------------------------------------------------
// qpwgraph_pipewire::Data -- PipeWire graph data structs.

struct qpwgraph_pipewire::Proxy
{
	qpwgraph_pipewire *pw;
	struct pw_proxy *proxy;
	void *info;
	pw_destroy_t destroy;
	struct spa_hook proxy_listener;
	struct spa_hook object_listener;
	int pending_seq;
	struct spa_list pending_link;
};

struct qpwgraph_pipewire::Object
{
	enum Type { Node, Port, Link, Device, Metadata, Profiler };

	Object(uint oid, Type otype) : id(oid), type(otype), p(nullptr) {}

	virtual ~Object() { destroy_proxy(); }

	void create_proxy(qpwgraph_pipewire *pw);
	void destroy_proxy ();

	uint id;
	Type type;

	Proxy *p;
};

struct qpwgraph_pipewire::Node : public qpwgraph_pipewire::Object
{
	Node (uint node_id) : Object(node_id, Type::Node) {}

	enum NodeType {
		None  = 0,
		Audio = 1,
		Video = 2,
		Midi  = 4
	};

	struct NameKey
	{
		NameKey (Node *node)
			: node_name(node->node_name),
				node_mode(node->node_mode),
				node_type(node->node_type) {}

		NameKey (const NameKey& key)
			: node_name(key.node_name),
				node_mode(key.node_mode),
				node_type(key.node_type) {}

		bool operator== (const NameKey& key) const
		{
			return node_type == key.node_type
				&& node_mode == key.node_mode
				&& node_name == key.node_name;
		}

		QString node_name;
		qpwgraph_item::Mode node_mode;
		uint node_type;
	};

	QString node_name;
	QString node_nick;
	qpwgraph_item::Mode node_mode;
	NodeType node_type;
	QList<qpwgraph_pipewire::Port *> node_ports;
	qpwgraph_item::Mode node_mode2;
	QIcon node_icon;
	QString media_name;
	bool node_changed;
	bool node_ready;
	uint name_num;
	float node_volume;	// cubic scale; negative if unknown.
	bool node_muted;
	QList<float> node_volumes;	// linear, one per channel.
	QString node_format;
	Stats node_stats;			// timing only.
	QElapsedTimer node_stats_age;
};

struct qpwgraph_pipewire::Port : public qpwgraph_pipewire::Object
{
	Port (uint port_id) : Object(port_id, Type::Port) {}

	enum Flags {
		None     = 0,
		Physical = 1,
		Terminal = 2,
		Monitor  = 4,
		Control  = 8
	};

	uint node_id;
	QString port_name;
	qpwgraph_item::Mode port_mode;
	uint port_type;
	Flags port_flags;
	QList<qpwgraph_pipewire::Link *> port_links;
};

struct qpwgraph_pipewire::Link : public qpwgraph_pipewire::Object
{
	Link (uint link_id) : Object(link_id, Type::Link) {}

	uint port1_id;
	uint port2_id;
};

struct qpwgraph_pipewire::Device : public qpwgraph_pipewire::Object
{
	Device (uint device_id) : Object(device_id, Type::Device) {}

	QHash<int, int> routes;	// active route index, by profile device.
};

struct qpwgraph_pipewire::Metadata : public qpwgraph_pipewire::Object
{
	Metadata (uint metadata_id) : Object(metadata_id, Type::Metadata) {}

	QHash<QString, QString> values;

	// Name of a default device.
	QString name(const QString& key) const
	{
		return QJsonDocument::fromJson(
			values.value(key).toUtf8()).object().value("name").toString();
	}
};

struct qpwgraph_pipewire::Meter
{
	struct pw_stream *stream;
	struct spa_hook listener;
	std::atomic<float> peak;
};

struct qpwgraph_pipewire::Data
{
	struct pw_thread_loop *loop;
	struct pw_context *context;

	struct pw_core *core;
	struct spa_hook core_listener;

	struct pw_registry *registry;
	struct spa_hook registry_listener;

	int pending_seq;
	struct spa_list pending;
	int last_seq;
	int last_res;
	bool error;

	typedef QMultiHash<Node::NameKey, uint> NodeNames;

	NodeNames *node_names;

	Metadata *metadata;	// the default one.
	Metadata *settings;
	Object *profiler;
};

inline uint qHash ( const qpwgraph_pipewire::Node::NameKey& key )
{
	return qHash(key.node_name) ^ qHash(uint(key.node_mode)) ^ qHash(key.node_type);
}


// sync-methods...
static
void qpwgraph_add_pending ( qpwgraph_pipewire::Proxy *p )
{
	qpwgraph_pipewire *pw = p->pw;
	qpwgraph_pipewire::Data *pd = pw->data();
	if (p->pending_seq == 0)
		spa_list_append(&pd->pending, &p->pending_link);
	p->pending_seq = pw_core_sync(pd->core, 0, p->pending_seq);
	pd->pending_seq = p->pending_seq;
}

static
void qpwgraph_remove_pending ( qpwgraph_pipewire::Proxy *p )
{
	if (p->pending_seq != 0) {
		spa_list_remove(&p->pending_link);
		p->pending_seq = 0;
	}
}
// sync-methods.


// node-events...
static
void qpwgraph_node_event_info ( void *data, const struct pw_node_info *info )
{
	qpwgraph_pipewire::Object *object
		= static_cast<qpwgraph_pipewire::Object *> (data);
	if (object && object->p) {
		info = pw_node_info_update((struct pw_node_info *)object->p->info, info);
		object->p->info = (void *)info;
		// Get node icon and media.name, if any...
		if (info && (info->change_mask & PW_NODE_CHANGE_MASK_PROPS)) {
			qpwgraph_pipewire::Node *node
				= static_cast<qpwgraph_pipewire::Node *> (object);
			if (node) {
				QIcon node_icon;
				const char *icon_name
					= spa_dict_lookup(info->props, PW_KEY_APP_ICON_NAME);
				if (icon_name && ::strlen(icon_name) > 0)
					node_icon = qpwgraph_icon(icon_name);
				if (node_icon.isNull())
					node_icon = qpwgraph_icon(node->node_name.toLower());
				if (node_icon.isNull()) {
					const char *client_api
						= spa_dict_lookup(info->props, PW_KEY_CLIENT_API);
					if (client_api && ::strlen(client_api) > 0) {
						if (::strcmp(client_api, "jack") == 0 ||
							::strcmp(client_api, "pipewire-jack") == 0) {
							node_icon = qpwgraph_icon(":images/itemJack.png");
						}
						else
						if (::strcmp(client_api, "pulse") == 0 ||
							::strcmp(client_api, "pipewire-pulse") == 0) {
							node_icon = qpwgraph_icon(":images/itemPulse.png");
						}
					}
				}
				if (!node_icon.isNull())
					node->node_icon = node_icon;
				const char *media_name
					= spa_dict_lookup(info->props, PW_KEY_MEDIA_NAME);
				if (media_name && ::strlen(media_name) > 0)
					node->media_name = media_name;
				node->node_changed = true;
				node->node_ready = true;
				if (object->p->pw)
					object->p->pw->changedNotify();
			}
		}
	}
}

static
QString qpwgraph_format_text ( const struct spa_pod *param )
{
	uint32_t media_type = 0;
	uint32_t media_subtype = 0;
	if (spa_format_parse(param, &media_type, &media_subtype) < 0
		|| media_subtype != SPA_MEDIA_SUBTYPE_raw)
		return QString();

	if (media_type == SPA_MEDIA_TYPE_audio) {
		struct spa_audio_info_raw info;
		spa_zero(info);
		if (spa_format_audio_raw_parse(param, &info) >= 0)
			return QString("%1 %2 Hz %3 ch")
				.arg(spa_debug_type_find_short_name(
					spa_type_audio_format, info.format))
				.arg(info.rate).arg(info.channels);
	}
	else
	if (media_type == SPA_MEDIA_TYPE_video) {
		struct spa_video_info_raw info;
		spa_zero(info);
		if (spa_format_video_raw_parse(param, &info) >= 0)
			return QString("%1 %2x%3")
				.arg(spa_debug_type_find_short_name(
					spa_type_video_format, info.format))
				.arg(info.size.width).arg(info.size.height);
	}

	return QString();
}

static
void qpwgraph_node_event_param (
	void *data, int /*seq*/, uint32_t id,
	uint32_t /*index*/, uint32_t /*next*/, const struct spa_pod *param )
{
	qpwgraph_pipewire::Object *object
		= static_cast<qpwgraph_pipewire::Object *> (data);
	if (object == nullptr || param == nullptr)
		return;

	qpwgraph_pipewire::Node *node
		= static_cast<qpwgraph_pipewire::Node *> (object);

	if (id == SPA_PARAM_Format) {
		node->node_format = qpwgraph_format_text(param);
		return;
	}

	if (id != SPA_PARAM_Props)
		return;

	float volume = node->node_volume;
	bool muted = node->node_muted;

	const struct spa_pod_prop *prop
		= spa_pod_find_prop(param, nullptr, SPA_PROP_channelVolumes);
	if (prop) {
		float volumes[SPA_AUDIO_MAX_CHANNELS];
		const uint32_t nvolumes = spa_pod_copy_array(
			&prop->value, SPA_TYPE_Float, volumes, SPA_AUDIO_MAX_CHANNELS);
		if (nvolumes > 0) {
			volume = ::cbrtf(*std::max_element(volumes, volumes + nvolumes));
			node->node_volumes = QList<float>(volumes, volumes + nvolumes);
		}
	}

	prop = spa_pod_find_prop(param, nullptr, SPA_PROP_mute);
	if (prop)
		spa_pod_get_bool(&prop->value, &muted);

	if (node->node_volume != volume || node->node_muted != muted) {
		node->node_volume = volume;
		node->node_muted = muted;
		if (object->p && object->p->pw)
			object->p->pw->changedNotify();
	}
}

static
const struct pw_node_events qpwgraph_node_events = {
	.version = PW_VERSION_NODE_EVENTS,
	.info = qpwgraph_node_event_info,
	.param = qpwgraph_node_event_param,
};
// node-events.


// port-events...
static
void qpwgraph_port_event_info ( void *data, const struct pw_port_info *info )
{
	qpwgraph_pipewire::Object *object
		= static_cast<qpwgraph_pipewire::Object *> (data);
	if (object && object->p) {
		info = pw_port_info_update((struct pw_port_info *)object->p->info, info);
		object->p->info = (void *)info;
	}
}

static
const struct pw_port_events qpwgraph_port_events = {
	.version = PW_VERSION_PORT_EVENTS,
	.info = qpwgraph_port_event_info,
};
// port-events.


// link-events...
static
void qpwgraph_link_event_info ( void *data, const struct pw_link_info *info )
{
	qpwgraph_pipewire::Object *object
		= static_cast<qpwgraph_pipewire::Object *> (data);
	if (object && object->p) {
		info = pw_link_info_update((struct pw_link_info *)object->p->info, info);
		object->p->info = (void *)info;
	}
}

static
const struct pw_link_events qpwgraph_link_events = {
	.version = PW_VERSION_LINK_EVENTS,
	.info = qpwgraph_link_event_info,
};
// link-events.


// device-events...
static
void qpwgraph_device_event_param (
	void *data, int /*seq*/, uint32_t id,
	uint32_t /*index*/, uint32_t /*next*/, const struct spa_pod *param )
{
	qpwgraph_pipewire::Device *device
		= static_cast<qpwgraph_pipewire::Device *> (
			static_cast<qpwgraph_pipewire::Object *> (data));
	if (device == nullptr || param == nullptr || id != SPA_PARAM_Route)
		return;

	int32_t route_index = -1;
	int32_t route_device = -1;
	if (spa_pod_parse_object(param,
			SPA_TYPE_OBJECT_ParamRoute, nullptr,
			SPA_PARAM_ROUTE_index,  SPA_POD_Int(&route_index),
			SPA_PARAM_ROUTE_device, SPA_POD_Int(&route_device)) >= 0)
		device->routes.insert(route_device, route_index);
}

static
const struct pw_device_events qpwgraph_device_events = {
	.version = PW_VERSION_DEVICE_EVENTS,
	.param = qpwgraph_device_event_param,
};
// device-events.


// metadata-events...
static
int qpwgraph_metadata_event_property ( void *data,
	uint32_t subject, const char *key, const char */*type*/, const char *value )
{
	qpwgraph_pipewire::Metadata *metadata
		= static_cast<qpwgraph_pipewire::Metadata *> (
			static_cast<qpwgraph_pipewire::Object *> (data));
	if (metadata == nullptr || subject != PW_ID_CORE)
		return 0;

	// No key stands for all of them...
	if (key == nullptr)
		metadata->values.clear();
	else
	if (value == nullptr)
		metadata->values.remove(key);
	else
		metadata->values.insert(key, QString::fromUtf8(value));

	if (metadata->p && metadata->p->pw)
		metadata->p->pw->changedNotify();

	return 0;
}

static
const struct pw_metadata_events qpwgraph_metadata_events = {
	.version = PW_VERSION_METADATA_EVENTS,
	.property = qpwgraph_metadata_event_property,
};
// metadata-events.


// profiler-events...
static
void qpwgraph_profiler_event_profile ( void *data, const struct spa_pod *pod )
{
	const qpwgraph_pipewire::Object *object
		= static_cast<qpwgraph_pipewire::Object *> (data);
	if (object == nullptr || object->p == nullptr || object->p->pw == nullptr)
		return;

	qpwgraph_pipewire *pw = object->p->pw;

	struct spa_pod *cycle;
	SPA_POD_STRUCT_FOREACH(pod, cycle) {
		if (!spa_pod_is_object_type(cycle, SPA_TYPE_OBJECT_Profiler))
			continue;
		// The clock and driver blocks always go before any followers...
		struct spa_fraction rate = SPA_FRACTION(0, 0);
		int64_t duration = 0;
		uint driver_id = 0;
		struct spa_pod_prop *prop;
		SPA_POD_OBJECT_FOREACH((struct spa_pod_object *)cycle, prop) {
			// All fields must be given a place to go...
			int32_t skip_int;
			int64_t skip_long;
			const char *skip_str;
			if (prop->key == SPA_PROFILER_clock) {
				spa_pod_parse_struct(&prop->value,
					SPA_POD_Int(&skip_int), SPA_POD_Int(&skip_int),
					SPA_POD_String(&skip_str), SPA_POD_Long(&skip_long),
					SPA_POD_Fraction(&rate), SPA_POD_Long(&skip_long),
					SPA_POD_Long(&duration));
				continue;
			}
			const bool is_driver = (prop->key == SPA_PROFILER_driverBlock);
			if (!is_driver && prop->key != SPA_PROFILER_followerBlock)
				continue;
			int32_t id = 0;
			int64_t signal = 0;
			int64_t awake = 0;
			int64_t finish = 0;
			int32_t xruns = -1;
			struct spa_fraction latency = SPA_FRACTION(0, 0);
			if (spa_pod_parse_struct(&prop->value,
					SPA_POD_Int(&id), SPA_POD_String(&skip_str),
					SPA_POD_Long(&skip_long), SPA_POD_Long(&signal),
					SPA_POD_Long(&awake), SPA_POD_Long(&finish),
					SPA_POD_Int(&skip_int), SPA_POD_Fraction(&latency),
					SPA_POD_OPT_Int(&xruns)) < 0)
				continue;
			if (is_driver)
				driver_id = uint(id);
			qpwgraph_pipewire::Node *node = pw->findNode(uint(id));
			if (node == nullptr)
				continue;
			qpwgraph_pipewire::Stats& stats = node->node_stats;
			stats.driver_id = driver_id;
			stats.quantum = int(duration * rate.num);
			stats.rate = int(rate.denom);
			// Skip the ones that are not done yet...
			if (awake >= signal && finish >= awake) {
				stats.wait = double(awake - signal) / 1000.0;
				stats.busy = double(finish - awake) / 1000.0;
			}
			stats.xruns = xruns;
			node->node_stats_age.start();
		}
	}
}

static
const struct pw_profiler_events qpwgraph_profiler_events = {
	.version = PW_VERSION_PROFILER_EVENTS,
	.profile = qpwgraph_profiler_event_profile,
};
// profiler-events.


// meter-events...
static
void qpwgraph_meter_event_process ( void *data )
{
	qpwgraph_pipewire::Meter *meter
		= static_cast<qpwgraph_pipewire::Meter *> (data);

	struct pw_buffer *buffer = pw_stream_dequeue_buffer(meter->stream);
	if (buffer == nullptr)
		return;

	const struct spa_data& d = buffer->buffer->datas[0];
	if (d.data) {
		const uint32_t offset = qMin(d.chunk->offset, d.maxsize);
		const uint32_t size = qMin(d.chunk->size, d.maxsize - offset);
		const float *samples = SPA_PTROFF(d.data, offset, const float);
		float peak = meter->peak.load();
		for (uint32_t i = 0; i < size / sizeof(float); ++i)
			peak = qMax(peak, ::fabsf(samples[i]));
		meter->peak.store(peak);
	}

	pw_stream_queue_buffer(meter->stream, buffer);
}

static
const struct pw_stream_events qpwgraph_meter_events = {
	.version = PW_VERSION_STREAM_EVENTS,
	.process = qpwgraph_meter_event_process,
};
// meter-events.


// proxy-events...
static void
qpwgraph_proxy_removed ( void *data )
{
	qpwgraph_pipewire::Object *object
		= static_cast<qpwgraph_pipewire::Object *> (data);
	if (object && object->p && object->p->proxy) {
		struct pw_proxy *proxy = object->p->proxy;
		object->p->proxy = nullptr;
		pw_proxy_destroy(proxy);
	}
}

static void
qpwgraph_proxy_destroy ( void *data )
{
	qpwgraph_pipewire::Object *object
		= static_cast<qpwgraph_pipewire::Object *> (data);
	if (object)
		object->destroy_proxy();
}

static
const struct pw_proxy_events qpwgraph_proxy_events = {
	.version = PW_VERSION_PROXY_EVENTS,
	.destroy = qpwgraph_proxy_destroy,
	.removed = qpwgraph_proxy_removed,
};
// proxy-events.

// proxy-methods...
void qpwgraph_pipewire::Object::create_proxy ( qpwgraph_pipewire *pw )
{
	if (p) return;

	const char *proxy_type = nullptr;
	uint32_t version = 0;
	pw_destroy_t destroy = nullptr;
	const void *events = nullptr;

	switch (type) {
	case Node:
		proxy_type = PW_TYPE_INTERFACE_Node;
		version = PW_VERSION_NODE;
		destroy = (pw_destroy_t) pw_node_info_free;
		events = &qpwgraph_node_events;
		break;
	case Port:
		proxy_type = PW_TYPE_INTERFACE_Port;
		version = PW_VERSION_PORT;
		destroy = (pw_destroy_t) pw_port_info_free;
		events = &qpwgraph_port_events;
		break;
	case Link:
		proxy_type = PW_TYPE_INTERFACE_Link;
		version = PW_VERSION_LINK;
		destroy = (pw_destroy_t) pw_link_info_free;
		events = &qpwgraph_link_events;
		break;
	case Device:
		proxy_type = PW_TYPE_INTERFACE_Device;
		version = PW_VERSION_DEVICE;
		events = &qpwgraph_device_events;
		break;
	case Metadata:
		proxy_type = PW_TYPE_INTERFACE_Metadata;
		version = PW_VERSION_METADATA;
		events = &qpwgraph_metadata_events;
		break;
	case Profiler:
		proxy_type = PW_TYPE_INTERFACE_Profiler;
		version = PW_VERSION_PROFILER;
		events = &qpwgraph_profiler_events;
		break;
	}

	struct pw_proxy *proxy = (struct pw_proxy *)pw_registry_bind(
		pw->data()->registry, id, proxy_type, version, sizeof(Proxy));
	if (proxy)
		p = (Proxy *)pw_proxy_get_user_data(proxy);
	if (p) {
		p->pw = pw;
		p->proxy = proxy;
		p->destroy = destroy;
		p->pending_seq = 0;
		pw_proxy_add_object_listener(proxy,
			&p->object_listener, events, this);
		pw_proxy_add_listener(proxy,
			&p->proxy_listener, &qpwgraph_proxy_events, this);
		if (type == Node) {
			// Get notified of volume, mute and format changes...
			uint32_t param_ids[] = { SPA_PARAM_Props, SPA_PARAM_Format };
			pw_node_subscribe_params((struct pw_node *)proxy, param_ids, 2);
		}
		else
		if (type == Device) {
			uint32_t param_ids[] = { SPA_PARAM_Route };
			pw_device_subscribe_params((struct pw_device *)proxy, param_ids, 1);
		}
	}
}

void qpwgraph_pipewire::Object::destroy_proxy (void)
{
	if (p == nullptr)
		return;

	spa_hook_remove(&p->object_listener);
	spa_hook_remove(&p->proxy_listener);

	qpwgraph_remove_pending(p);

	if (p->info && p->destroy) {
		p->destroy(p->info);
		p->info = nullptr;
	}

	if (p->proxy) {
		pw_proxy_destroy(p->proxy);
		p->proxy = nullptr;
	}

	p = nullptr;
}
// proxy-methods.


// registry-events...
static
void qpwgraph_registry_event_global (
	void *data,
	uint32_t id,
	uint32_t permissions,
	const char *type,
	uint32_t version,
	const struct spa_dict *props )
{
	if (props == nullptr)
		return;

	qpwgraph_pipewire *pw = static_cast<qpwgraph_pipewire *> (data);
#ifdef CONFIG_DEBUG
	qDebug("qpwgraph_registry_event_global[%p]: id:%u type:%s/%u", pw, id, type, version);
#endif

	int nchanged = 0;

	if (::strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
		const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
		if (name && ::strcmp(name, METER_NODE_NAME) == 0)
			return;
		QString node_name;
		const char *str = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
		const char *nick = spa_dict_lookup(props, PW_KEY_NODE_NICK);
		if (str == nullptr || ::strlen(str) < 1)
			str = nick;
		if (str == nullptr || ::strlen(str) < 1)
			str = nick = spa_dict_lookup(props, PW_KEY_NODE_NAME);
		if (str == nullptr || ::strlen(str) < 1)
			str = "node";
		const char *app = spa_dict_lookup(props, PW_KEY_APP_NAME);
		if (app && ::strlen(app) > 0 && ::strcmp(app, str) != 0) {
			node_name += app;
			node_name += '/';
		}
		node_name += str;
		const QString node_nick(nick ? nick : str);
		qpwgraph_item::Mode node_mode = qpwgraph_item::None;
		uint node_types = qpwgraph_pipewire::Node::None;
		str = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
		if (str) {
			const QString media_class(str);
			if (media_class.contains("Source") ||
				media_class.contains("Output"))
				node_mode = qpwgraph_item::Output;
			else
			if (media_class.contains("Sink") ||
				media_class.contains("Input"))
				node_mode = qpwgraph_item::Input;
			if (media_class.contains("Audio"))
				node_types |= qpwgraph_pipewire::Node::Audio;
			if (media_class.contains("Video"))
				node_types |= qpwgraph_pipewire::Node::Video;
			if (media_class.contains("Midi"))
				node_types |= qpwgraph_pipewire::Node::Midi;
		}
		if (node_mode == qpwgraph_item::None) {
			str = spa_dict_lookup(props, PW_KEY_MEDIA_CATEGORY);
			if (str) {
				const QString media_category(str);
				if (media_category.contains("Duplex"))
					node_mode = qpwgraph_item::Duplex;
			}
		}
		if (pw->createNode(id, node_name, node_nick, node_mode, node_types))
			++nchanged;
	}
	else
	if (::strcmp(type, PW_TYPE_INTERFACE_Port) == 0) {
		const char *str = spa_dict_lookup(props, PW_KEY_NODE_ID);
		const uint node_id = (str ? uint(::atoi(str)) : 0);
		QString port_name;
		str = spa_dict_lookup(props, PW_KEY_PORT_ALIAS);
		if (str == nullptr)
			str = spa_dict_lookup(props, PW_KEY_PORT_NAME);
		if (str == nullptr)
			str = "port";
		port_name += str;
		qpwgraph_pipewire::Node *n = pw->findNode(node_id);
		uint port_type = qpwgraph_pipewire::otherPortType();
		str = spa_dict_lookup(props, PW_KEY_FORMAT_DSP);
		if (str)
			port_type = qpwgraph_item::itemType(str);
		else
		if (n && n->node_type == qpwgraph_pipewire::Node::Video)
			port_type = qpwgraph_pipewire::videoPortType();
		qpwgraph_item::Mode port_mode = qpwgraph_item::None;
		str = spa_dict_lookup(props, PW_KEY_PORT_DIRECTION);
		if (str) {
			if (::strcmp(str, "in") == 0)
				port_mode = qpwgraph_item::Input;
			else
			if (::strcmp(str, "out") == 0)
				port_mode = qpwgraph_item::Output;
		}
		uint port_flags = qpwgraph_pipewire::Port::None;
		if (n && (n->node_mode != qpwgraph_item::Duplex))
			port_flags |= qpwgraph_pipewire::Port::Terminal;
		str = spa_dict_lookup(props, PW_KEY_PORT_PHYSICAL);
		if (str && pw_properties_parse_bool(str))
			port_flags |= qpwgraph_pipewire::Port::Physical;
		str = spa_dict_lookup(props, PW_KEY_PORT_TERMINAL);
		if (str && pw_properties_parse_bool(str))
			port_flags |= qpwgraph_pipewire::Port::Terminal;
		str = spa_dict_lookup(props, PW_KEY_PORT_MONITOR);
		if (str && pw_properties_parse_bool(str))
			port_flags |= qpwgraph_pipewire::Port::Monitor;
		str = spa_dict_lookup(props, PW_KEY_PORT_CONTROL);
		if (str && pw_properties_parse_bool(str))
			port_flags |= qpwgraph_pipewire::Port::Control;
		if (pw->createPort(id, node_id, port_name, port_mode, port_type, port_flags))
			++nchanged;
	}
	else
	if (::strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
		const char *str = spa_dict_lookup(props, PW_KEY_LINK_OUTPUT_PORT);
		const uint port1_id = (str ? uint(pw_properties_parse_int(str)) : 0);
		str = spa_dict_lookup(props, PW_KEY_LINK_INPUT_PORT);
		const uint port2_id = (str ? uint(pw_properties_parse_int(str)) : 0);
		if (pw->createLink(id, port1_id, port2_id))
			++nchanged;
	}
	else
	if (::strcmp(type, PW_TYPE_INTERFACE_Device) == 0) {
		pw->addObjectEx(id, new qpwgraph_pipewire::Device(id));
	}
	else
	if (::strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
		const char *name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
		if (name && ::strcmp(name, "default") == 0) {
			pw->data()->metadata = new qpwgraph_pipewire::Metadata(id);
			pw->addObjectEx(id, pw->data()->metadata);
		}
		else
		if (name && ::strcmp(name, "settings") == 0) {
			pw->data()->settings = new qpwgraph_pipewire::Metadata(id);
			pw->addObjectEx(id, pw->data()->settings);
		}
	}
	else
	if (::strcmp(type, PW_TYPE_INTERFACE_Profiler) == 0) {
		pw->data()->profiler = new qpwgraph_pipewire::Object(
			id, qpwgraph_pipewire::Object::Profiler);
		pw->addObjectEx(id, pw->data()->profiler);
	}

	if (nchanged > 0)
		pw->changedNotify();
}

static
void qpwgraph_registry_event_global_remove ( void *data, uint32_t id )
{
	qpwgraph_pipewire *pw = static_cast<qpwgraph_pipewire *> (data);
#ifdef CONFIG_DEBUG
	qDebug("qpwgraph_registry_event_global_remove[%p]: id:%u", pw, id);
#endif

	pw->removeObjectEx(id);
	pw->changedNotify();
}

static
const struct pw_registry_events qpwgraph_registry_events = {
	.version = PW_VERSION_REGISTRY_EVENTS,
	.global = qpwgraph_registry_event_global,
	.global_remove = qpwgraph_registry_event_global_remove,
};
// registry-events.


// core-events...
static
void qpwgraph_core_event_info ( void *data, const struct pw_core_info *info )
{
	qpwgraph_pipewire *pw = static_cast<qpwgraph_pipewire *> (data);
	qpwgraph_pipewire::Data *pd = pw->data();
#ifdef CONFIG_DEBUG
	qDebug("qpwgraph_core_event_info[%p]: name:%s", pd, info->name);
#endif

	pw->setRemoteName(info->name);
	pw->changedNotify();
}

static
void qpwgraph_core_event_done ( void *data, uint32_t id, int seq )
{
	qpwgraph_pipewire *pw = static_cast<qpwgraph_pipewire *> (data);
	qpwgraph_pipewire::Data *pd = pw->data();
#ifdef CONFIG_DEBUG
	qDebug("qpwgraph_core_event_done[%p]: id:%u seq:%d", pd, id, seq);
#endif

	struct qpwgraph_pipewire::Proxy *p, *q;
	spa_list_for_each_safe(p, q, &pd->pending, pending_link) {
		if (p->pending_seq == seq)
			qpwgraph_remove_pending(p);
	}

	if (id == PW_ID_CORE) {
		pd->last_seq = seq;
		if (pd->pending_seq == seq)
			pw_thread_loop_signal(pd->loop, false);
	}
}

static
void qpwgraph_core_event_error (
	void *data, uint32_t id, int seq, int res, const char *message )
{
	qpwgraph_pipewire *pw = static_cast<qpwgraph_pipewire *> (data);
	qpwgraph_pipewire::Data *pd = pw->data();
#ifdef CONFIG_DEBUG
	qDebug("qpwgraph_core_event_error[%p]: id:%u seq:%d res:%d : %s", pd, id, seq, res, message);
#endif

	if (id == PW_ID_CORE) {
		pd->last_res = res;
		if (res == -EPIPE) {
			pd->error = true;
			pw->changedNotify(); // Get it noticed and reconnected.
		}
	}

	pw_thread_loop_signal(pd->loop, false);
}

static
const struct pw_core_events qpwgraph_core_events = {
	.version = PW_VERSION_CORE_EVENTS,
	.info = qpwgraph_core_event_info,
	.done = qpwgraph_core_event_done,
	.error = qpwgraph_core_event_error,
};
// core-events.


// link-events...
static
int qpwgraph_link_proxy_sync ( qpwgraph_pipewire *pw )
{
	qpwgraph_pipewire::Data *pd = pw->data();

	if (pw_thread_loop_in_thread(pd->loop))
		return 0;

	pd->pending_seq = pw_proxy_sync((struct pw_proxy *)pd->core, pd->pending_seq);

	while (true) {
		pw_thread_loop_wait(pd->loop);
		if (pd->error)
			return pd->last_res;
		if (pd->pending_seq == pd->last_seq)
			break;
	}

	return 0;
}

static
void qpwgraph_link_proxy_error ( void *data, int seq, int res, const char *message )
{
#ifdef CONFIG_DEBUG
	qDebug("qpwgraph_link_proxy_error: seq:%d res:%d : %s", seq, res, message);
#endif

	int *link_res = (int *)data;
	*link_res = res;
}

static
const struct pw_proxy_events qpwgraph_link_proxy_events = {
	.version = PW_VERSION_PROXY_EVENTS,
	.error = qpwgraph_link_proxy_error,
};

// Create a remote object that outlives us; return an error code, if any.
static
int qpwgraph_create_object ( qpwgraph_pipewire *pw,
	const char *factory, const char *type, uint32_t version,
	const struct spa_dict *props )
{
	struct pw_proxy *proxy = (struct pw_proxy *)pw_core_create_object(
		pw->data()->core, factory, type, version, props, 0);
	if (proxy == nullptr)
		return -errno;

	int link_res = 0;
	struct spa_hook listener;
	spa_zero(listener);
	pw_proxy_add_listener(proxy,
		&listener, &qpwgraph_link_proxy_events, &link_res);
	const int res = qpwgraph_link_proxy_sync(pw);
	spa_hook_remove(&listener);
	pw_proxy_destroy(proxy);

	return (link_res < 0 ? link_res : res);
}
// link-events.


//----------------------------------------------------------------------------
// qpwgraph_pipewire -- PipeWire graph driver

// Constructor.
qpwgraph_pipewire::qpwgraph_pipewire ( qpwgraph_canvas *canvas )
	: qpwgraph_sect(canvas), m_data(nullptr)
{
	if (!open())
		QTimer::singleShot(3000, this, SLOT(reset()));
}


// Destructor.
qpwgraph_pipewire::~qpwgraph_pipewire (void)
{
	close();
}


// Client methods.
bool qpwgraph_pipewire::open (void)
{
	QMutexLocker locker1(&m_mutex1);

	pw_init(nullptr, nullptr);

	m_data = new Data;
	spa_zero(*m_data);
	spa_list_init(&m_data->pending);
	m_data->pending_seq = 0;

	m_data->loop = pw_thread_loop_new("qpwgraph_thread_loop", nullptr);
	if (m_data->loop == nullptr) {
		qDebug("pw_thread_loop_new: Can't create thread loop.");
		delete m_data;
		pw_deinit();
		return false;
	}

	pw_thread_loop_lock(m_data->loop);

	struct pw_loop *loop = pw_thread_loop_get_loop(m_data->loop);
	m_data->context = pw_context_new(loop,
		nullptr /*properties*/, 0 /*user_data size*/);
	if (m_data->context == nullptr) {
		qDebug("pw_context_new: Can't create context.");
		pw_thread_loop_unlock(m_data->loop);
		pw_thread_loop_destroy(m_data->loop);
		delete m_data;
		m_data = nullptr;
		pw_deinit();
		return false;
	}

	// Needed to get any profiling events; no harm done if missing.
	pw_context_load_module(m_data->context,
		PW_EXTENSION_MODULE_PROFILER, nullptr, nullptr);

	struct pw_properties *props = nullptr;
	if (!m_remote_name.isEmpty()) {
		props = pw_properties_new(PW_KEY_REMOTE_NAME,
			m_remote_name.toUtf8().constData(), nullptr);
	}

	m_data->core = pw_context_connect(m_data->context,
		props, 0 /*user_data size*/);
	if (m_data->core == nullptr) {
		qDebug("pw_context_connect: Can't connect context.");
		pw_thread_loop_unlock(m_data->loop);
		pw_context_destroy(m_data->context);
		pw_thread_loop_destroy(m_data->loop);
		delete m_data;
		m_data = nullptr;
		pw_deinit();
		return false;
	}

	pw_core_add_listener(m_data->core,
		&m_data->core_listener, &qpwgraph_core_events, this);

	m_data->registry = pw_core_get_registry(m_data->core,
		PW_VERSION_REGISTRY, 0 /*user_data size*/);

	pw_registry_add_listener(m_data->registry,
		&m_data->registry_listener, &qpwgraph_registry_events, this);

	m_data->pending_seq = 0;
	m_data->last_seq = 0;
	m_data->error = false;
	m_data->node_names = new Data::NodeNames;

	pw_thread_loop_start(m_data->loop);
	pw_thread_loop_unlock(m_data->loop);
	return true;
}


void qpwgraph_pipewire::close (void)
{
	if (m_data == nullptr)
		return;

	setMeters(QSet<uint>());

	QMutexLocker locker1(&m_mutex1);

	pw_thread_loop_lock(m_data->loop);

	clearObjects();

	pw_thread_loop_unlock(m_data->loop);

	if (m_data->loop)
		pw_thread_loop_stop(m_data->loop);

	if (m_data->registry) {
		spa_hook_remove(&m_data->registry_listener);
		pw_proxy_destroy((struct pw_proxy*)m_data->registry);
	}

	if (m_data->core) {
		spa_hook_remove(&m_data->core_listener);
		pw_core_disconnect(m_data->core);
	}

	if (m_data->context)
		pw_context_destroy(m_data->context);

	if (m_data->loop)
		pw_thread_loop_destroy(m_data->loop);

	if (m_data->node_names)
		delete m_data->node_names;

	delete m_data;
	m_data = nullptr;

	pw_deinit();
}


// Get a brand new core and context...
void qpwgraph_pipewire::reset (void)
{
	clearItems();

	close();

	if (!open()) {
		changedNotify(); // Nothing left to show.
		QTimer::singleShot(3000, this, SLOT(reset()));
	}
}


// Callback notifiers.
void qpwgraph_pipewire::changedNotify (void)
{
	emit changed();
}


// PipeWire port (dis)connection.
void qpwgraph_pipewire::connectPorts (
	qpwgraph_port *port1, qpwgraph_port *port2, bool is_connect )
{
	if (m_data == nullptr)
		return;

	if (port1 == nullptr || port2 == nullptr)
		return;

	const qpwgraph_node *node1 = port1->portNode();
	const qpwgraph_node *node2 = port2->portNode();

	if (node1 == nullptr || node2 == nullptr)
		return;

	QMutexLocker locker1(&m_mutex1);

	pw_thread_loop_lock(m_data->loop);

	Port *p1 = findPort(port1->portId());
	Port *p2 = findPort(port2->portId());

	if ((p1 == nullptr || p2 == nullptr) ||
		(p1->port_mode & qpwgraph_item::Output) == 0 ||
		(p2->port_mode & qpwgraph_item::Input)  == 0 ||
		(p1->port_type != p2->port_type)) {
		pw_thread_loop_unlock(m_data->loop);
		return;
	}

	if (!is_connect) {
		// Disconnect ports...
		foreach (Link *link, p1->port_links) {
			if ((link->port1_id == p1->id) &&
				(link->port2_id == p2->id)) {
				pw_registry_destroy(m_data->registry, link->id);
				qpwgraph_link_proxy_sync(this);
				break;
			}
		}
		pw_thread_loop_unlock(m_data->loop);
		return;
	}

	// Connect ports...
	char val[4][16];
	::snprintf(val[0], sizeof(val[0]), "%u", p1->node_id);
	::snprintf(val[1], sizeof(val[1]), "%u", p1->id);
	::snprintf(val[2], sizeof(val[2]), "%u", p2->node_id);
	::snprintf(val[3], sizeof(val[3]), "%u", p2->id);

	struct spa_dict props;
	struct spa_dict_item items[6];
	props = SPA_DICT_INIT(items, 0);
	items[props.n_items++] = SPA_DICT_ITEM_INIT(PW_KEY_LINK_OUTPUT_NODE, val[0]);
	items[props.n_items++] = SPA_DICT_ITEM_INIT(PW_KEY_LINK_OUTPUT_PORT, val[1]);
	items[props.n_items++] = SPA_DICT_ITEM_INIT(PW_KEY_LINK_INPUT_NODE,  val[2]);
	items[props.n_items++] = SPA_DICT_ITEM_INIT(PW_KEY_LINK_INPUT_PORT,  val[3]);
	items[props.n_items++] = SPA_DICT_ITEM_INIT(PW_KEY_OBJECT_LINGER,    "true");
	const char *str = ::getenv("PIPEWIRE_LINK_PASSIVE");
	if (str && pw_properties_parse_bool(str))
		items[props.n_items++] = SPA_DICT_ITEM_INIT(PW_KEY_LINK_PASSIVE, "true");

	qpwgraph_create_object(this,
		"link-factory", PW_TYPE_INTERFACE_Link, PW_VERSION_LINK, &props);

	pw_thread_loop_unlock(m_data->loop);
}


// PipeWire node type inquirer. (static)
bool qpwgraph_pipewire::isNodeType ( uint node_type )
{
	return (node_type == qpwgraph_pipewire::nodeType());
}


// PipeWire node type.
uint qpwgraph_pipewire::nodeType (void)
{
	static
	const uint PipeWireNodeType
		= qpwgraph_item::itemType("PIPEWIRE_NODE_TYPE");

	return PipeWireNodeType;
}


// PipeWire port type(s) inquirer. (static)
bool qpwgraph_pipewire::isPortType ( uint port_type )
{
	return port_type == audioPortType()
		|| port_type == midiPortType()
		|| port_type == videoPortType()
		|| port_type == otherPortType();
}

uint qpwgraph_pipewire::audioPortType (void)
{
	return qpwgraph_item::itemType(DEFAULT_AUDIO_TYPE);
}

uint qpwgraph_pipewire::midiPortType (void)
{
	return qpwgraph_item::itemType(DEFAULT_MIDI_TYPE);
}

uint qpwgraph_pipewire::midi2PortType (void)
{
	return qpwgraph_item::itemType(DEFAULT_MIDI2_TYPE);
}

uint qpwgraph_pipewire::videoPortType (void)
{
	return qpwgraph_item::itemType(DEFAULT_VIDEO_TYPE);
}

uint qpwgraph_pipewire::otherPortType (void)
{
	return qpwgraph_item::itemType("PIPEWIRE_PORT_TYPE");
}


// PipeWire node:port finder and creator if not existing.
bool qpwgraph_pipewire::findNodePort (
	uint node_id, uint port_id,  qpwgraph_item::Mode port_mode,
	qpwgraph_node **node, qpwgraph_port **port, bool add_new )
{
	qpwgraph_canvas *canvas = qpwgraph_sect::canvas();
	if (canvas == nullptr)
		return false;

	Node *n = findNode(node_id);
	if (n == nullptr)
		return false;
	if (!n->node_ready)
		return false;

	Port *p = findPort(port_id);
	if (p == nullptr)
		return false;

	const uint node_type
		= qpwgraph_pipewire::nodeType();
	qpwgraph_item::Mode node_mode
		= port_mode;//n->node_mode2;
	const uint port_type
		= p->port_type;

	*node = qpwgraph_sect::findNode(node_id, node_mode, node_type);
	*port = nullptr;

	if (*node == nullptr) {
		const uint port_flags = p->port_flags;
		const uint port_flags_mask
			= (Port::Physical | Port::Terminal);
		if ((port_flags & port_flags_mask) != port_flags_mask) {
			node_mode = n->node_mode2;//qpwgraph_item::Duplex;
			*node = qpwgraph_sect::findNode(node_id, node_mode, node_type);
		}
	}

	if (*node && n->node_changed) {
		canvas->releaseNode(*node);
		*node = nullptr;
	}

	if (*node)
		*port = (*node)->findPort(port_id, port_mode, port_type);

	if (add_new && *node == nullptr) {
		QString node_name = n->node_name;
		if ((p->port_flags & Port::Physical) == Port::None) {
			if (p->port_flags & Port::Monitor) {
				node_name += ' ';
				node_name += "[Monitor]";
			}
			if (p->port_flags & Port::Control) {
				node_name += ' ';
				node_name += "[Control]";
			}
		}
		if (!canvas->isFilterNodes(node_name)) {
			*node = new qpwgraph_node(node_id, node_name, node_mode, node_type);
			(*node)->setNodeIcon(n->node_icon);
			(*node)->setNodeNum(n->name_num);
			(*node)->setNodeLabel(n->media_name);
			(*node)->setNodePrefix(n->node_nick);
			(*node)->setNodeNameEx(canvas->isMergerNodes(node_name));
			(*node)->setNodeLabelEx(true);
			n->node_changed = false;
			qpwgraph_sect::addItem(*node);
		}
	}

	if (add_new && *port == nullptr && *node) {
		*port = (*node)->addPort(port_id, p->port_name, port_mode, port_type);
		(*port)->updatePortTypeColors(canvas);
		(*port)->setPortLabelEx(true);
		qpwgraph_sect::addItem(*port);
	}

	return (*node && *port);
}


// PipeWire graph updaters.
void qpwgraph_pipewire::updateItems (void)
{
	if (m_data == nullptr)
		return;

#ifdef CONFIG_DEBUG
	qDebug("qpwgraph_pipewire::updateItems()");
#endif
	QMutexLocker locker1(&m_mutex1);
	QMutexLocker locker2(&m_mutex2);

	// 0. Check for core errors...
	//
	if (m_data->error) {
		QTimer::singleShot(3000, this, SLOT(reset()));
		return;
	}

	// 1. Nodes/ports inventory...
	//
	QList<qpwgraph_port *> ports;

	foreach (Object *object, m_objects) {
		if (object->type != Object::Node)
			continue;
		Node *n1 = static_cast<Node *> (object);
		if (!n1->node_ready)
			continue;
		foreach (const Port *p1, n1->node_ports) {
			const qpwgraph_item::Mode port_mode1
				= p1->port_mode;
			qpwgraph_node *node1 = nullptr;
			qpwgraph_port *port1 = nullptr;
			if (findNodePort(n1->id, p1->id,
					port_mode1, &node1, &port1, true)) {
				node1->setMarked(true);
				port1->setMarked(true);
				if ((port_mode1 & qpwgraph_item::Output)
					&& (!p1->port_links.isEmpty())) {
					ports.append(port1);
				}
			}
		}
	}

	// 2. Links inventory...
	//
	foreach (qpwgraph_port *port1, ports) {
		Port *p1 = findPort(port1->portId());
		if (p1 == nullptr)
			continue;
		foreach (const Link *link, p1->port_links) {
			Port *p2 = findPort(link->port2_id);
			if (p2 == nullptr)
				continue;
			const qpwgraph_item::Mode port_mode2
				= qpwgraph_item::Input;
			qpwgraph_node *node2 = nullptr;
			qpwgraph_port *port2 = nullptr;
			if (findNodePort(p2->node_id, link->port2_id,
					port_mode2, &node2, &port2, false)) {
				qpwgraph_connect *connect = port1->findConnect(port2);
				if (connect == nullptr) {
					connect = new qpwgraph_connect();
					connect->setPort1(port1);
					connect->setPort2(port2);
					connect->updatePortTypeColors();
					connect->updatePath();
					qpwgraph_sect::addItem(connect);
				}
				if (connect)
					connect->setMarked(true);
			}
		}
	}

	// 3. Clean-up all un-marked items...
	//
	qpwgraph_sect::resetItems(qpwgraph_pipewire::nodeType());
}


void qpwgraph_pipewire::clearItems (void)
{
	if (m_data == nullptr)
		return;

#ifdef CONFIG_DEBUG
	qDebug("qpwgraph_pipewire::clearItems()");
#endif
	QMutexLocker locker1(&m_mutex1);

	// Clean-up all items...
	//
	qpwgraph_sect::clearItems(qpwgraph_pipewire::nodeType());
}


// Node details for the audio flow view.
void qpwgraph_pipewire::flowNode (
	uint node_id, qpwgraph_flow_graph::Node& node2, QSet<uint>& monitors ) const
{
	if (m_data == nullptr)
		return;

	// All objects are changed under the loop lock...
	pw_thread_loop_lock(m_data->loop);

	const Node *node = findNode(node_id);
	const struct pw_node_info *info = nullptr;
	if (node && node->p)
		info = static_cast<const struct pw_node_info *> (node->p->info);
	if (info && info->props) {
		const auto prop = [info](const char *key) {
			return QString::fromUtf8(spa_dict_lookup(info->props, key));
		};
		for (const char *key : {
				PW_KEY_NODE_DESCRIPTION, PW_KEY_NODE_NICK, PW_KEY_NODE_NAME }) {
			const QString& name = prop(key);
			if (!name.isEmpty()) {
				node2.name = name;
				break;
			}
		}
		node2.app = prop(PW_KEY_APP_NAME);
		node2.media_name = prop(PW_KEY_MEDIA_NAME);
		node2.media_class = prop(PW_KEY_MEDIA_CLASS);
		node2.link_group = prop(PW_KEY_NODE_LINK_GROUP);
		node2.device = !prop(PW_KEY_DEVICE_ID).isEmpty()
			|| !prop(PW_KEY_DEVICE_API).isEmpty();
		for (const QString& icon : {
				prop(PW_KEY_APP_ICON_NAME),
				prop(PW_KEY_APP_PROCESS_BINARY),
				node2.app.toLower(), node2.name.toLower() }) {
			if (!icon.isEmpty())
				node2.icons.append(icon);
		}
		const QString& node_name = prop(PW_KEY_NODE_NAME);
		const Metadata *metadata = m_data->metadata;
		node2.is_default = metadata && !node_name.isEmpty()
			&& node_name == metadata->name(
				node2.media_class.contains("Source")
					? "default.audio.source" : "default.audio.sink");
		node2.mix = !prop(MIX_NODE_KEY).isEmpty();
		node2.volume = node->node_volume;
		node2.muted = node->node_muted;
		foreach (const Port *port, node->node_ports) {
			if (port->port_flags & Port::Monitor)
				monitors.insert(port->id);
		}
	}

	pw_thread_loop_unlock(m_data->loop);
}


// Node volume and mute control.
void qpwgraph_pipewire::setNodeVolume (
	uint node_id, float volume, bool muted )
{
	if (m_data == nullptr)
		return;

	pw_thread_loop_lock(m_data->loop);

	const Node *node = findNode(node_id);
	if (node == nullptr || node->p == nullptr || node->node_volumes.isEmpty()) {
		pw_thread_loop_unlock(m_data->loop);
		return;
	}

	// Keep the balance between channels...
	QList<float> volumes = node->node_volumes;
	const float max_volume = *std::max_element(volumes.begin(), volumes.end());
	const float new_volume = volume * volume * volume;
	for (float& v : volumes)
		v = (max_volume > 0.0f ? new_volume * v / max_volume : new_volume);

	// Hardware volume belongs to the device route, if there's one...
	const struct pw_node_info *info
		= static_cast<const struct pw_node_info *> (node->p->info);
	const auto prop = [info](const char *key) {
		const char *str = (info && info->props
			? spa_dict_lookup(info->props, key) : nullptr);
		return (str ? ::atoi(str) : -1);
	};
	const int route_device = prop("card.profile.device");
	Object *object = findObject(uint(prop(PW_KEY_DEVICE_ID)));
	const Device *device = (object && object->type == Object::Device
		? static_cast<Device *> (object) : nullptr);
	const bool is_route = device && device->p
		&& device->routes.contains(route_device);

	uint8_t buffer[2048];
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	struct spa_pod_frame f[2];
	if (is_route) {
		spa_pod_builder_push_object(&b, &f[0],
			SPA_TYPE_OBJECT_ParamRoute, SPA_PARAM_Route);
		spa_pod_builder_add(&b,
			SPA_PARAM_ROUTE_index, SPA_POD_Int(device->routes.value(route_device)),
			SPA_PARAM_ROUTE_device, SPA_POD_Int(route_device),
			SPA_PARAM_ROUTE_save, SPA_POD_Bool(true), 0);
		spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_props, 0);
	}
	spa_pod_builder_push_object(&b, &f[1],
		SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	spa_pod_builder_add(&b,
		SPA_PROP_mute, SPA_POD_Bool(muted),
		SPA_PROP_channelVolumes, SPA_POD_Array(sizeof(float),
			SPA_TYPE_Float, uint32_t(volumes.count()), volumes.constData()), 0);
	const struct spa_pod *param
		= static_cast<const struct spa_pod *> (spa_pod_builder_pop(&b, &f[1]));
	if (is_route) {
		param = static_cast<const struct spa_pod *> (
			spa_pod_builder_pop(&b, &f[0]));
		pw_device_set_param((struct pw_device *)device->p->proxy,
			SPA_PARAM_Route, 0, param);
	}
	else pw_node_set_param((struct pw_node *)node->p->proxy,
		SPA_PARAM_Props, 0, param);

	pw_thread_loop_unlock(m_data->loop);
}


// Make it the default audio output or input device.
void qpwgraph_pipewire::setDefaultNode ( uint node_id )
{
	if (m_data == nullptr)
		return;

	pw_thread_loop_lock(m_data->loop);

	const Node *node = findNode(node_id);
	const Metadata *metadata = m_data->metadata;
	const struct pw_node_info *info = (node && node->p
		? static_cast<const struct pw_node_info *> (node->p->info) : nullptr);
	if (info && info->props && metadata && metadata->p) {
		const QString& name
			= QString::fromUtf8(spa_dict_lookup(info->props, PW_KEY_NODE_NAME));
		const QByteArray& media_class
			= spa_dict_lookup(info->props, PW_KEY_MEDIA_CLASS);
		const QByteArray& value = QJsonDocument(
			QJsonObject({{ "name", name }})).toJson(QJsonDocument::Compact);
		pw_metadata_set_property((struct pw_metadata *)metadata->p->proxy,
			PW_ID_CORE, media_class.contains("Source")
				? "default.configured.audio.source"
				: "default.configured.audio.sink",
			"Spa:String:JSON", value.constData());
	}

	pw_thread_loop_unlock(m_data->loop);
}


// Virtual mixes get created on PipeWire start by a configuration file
// of our own; JSON is just as good there and that's how it's read back.
static
QString qpwgraph_mixes_path (void)
{
	return QStandardPaths::writableLocation(
		QStandardPaths::GenericConfigLocation)
		+ "/pipewire/pipewire.conf.d/qpwgraph-mixes.conf";
}

// Replace the mix of the given node name (or remove it, if args is empty).
static
QString qpwgraph_save_mix ( const QString& node_name, const QJsonObject& args )
{
	const QString& path = qpwgraph_mixes_path();

	QJsonObject root;
	QFile file(path);
	if (file.exists()) {
		if (!file.open(QIODevice::ReadOnly))
			return path + ": " + file.errorString();
		// Never lose what cannot be read...
		QJsonParseError error;
		root = QJsonDocument::fromJson(file.readAll(), &error).object();
		if (error.error != QJsonParseError::NoError)
			return path + ": " + error.errorString();
		file.close();
	}
	else
	if (args.isEmpty())
		return QString();

	QJsonArray objects;
	for (const QJsonValue& value : root.value("context.objects").toArray()) {
		if (value.toObject().value("args").toObject()
				.value(PW_KEY_NODE_NAME).toString() != node_name)
			objects.append(value);
	}
	if (!args.isEmpty()) {
		objects.append(QJsonObject({
			{ "factory", "adapter" },
			{ "flags", QJsonArray({ "nofail" }) },
			{ "args", args } }));
	}

	if (objects.isEmpty()) {
		if (!file.remove())
			return path + ": " + file.errorString();
		return QString();
	}

	root.insert("context.objects", objects);
	QDir().mkpath(QFileInfo(path).path());
	QSaveFile file2(path);
	if (!file2.open(QIODevice::WriteOnly)
		|| file2.write(QJsonDocument(root).toJson()) < 0
		|| !file2.commit())
		return path + ": " + file2.errorString();

	return QString();
}


QString qpwgraph_pipewire::createMix ( const QString& name )
{
	if (m_data == nullptr)
		return tr("Not connected to PipeWire.");

	const QString& node_name
		= "qpwgraph.mix." + QUuid::createUuid().toString(QUuid::Id128).left(8);
	const QJsonObject args({
		{ "factory.name", "support.null-audio-sink" },
		{ PW_KEY_NODE_NAME, node_name },
		{ PW_KEY_NODE_DESCRIPTION, name },
		{ PW_KEY_MEDIA_CLASS, "Audio/Sink" },
		{ "audio.position", "FL,FR" },
		{ "monitor.channel-volumes", "true" }, // volume applies to outputs.
		{ PW_KEY_OBJECT_LINGER, "true" },
		{ MIX_NODE_KEY, "true" } });

	const QString& error = qpwgraph_save_mix(node_name, args);
	if (!error.isEmpty())
		return error;

	struct pw_properties *props = pw_properties_new(nullptr, nullptr);
	for (auto iter = args.begin(); iter != args.end(); ++iter)
		pw_properties_set(props, iter.key().toUtf8().constData(),
			iter.value().toString().toUtf8().constData());

	int res = 0;
	{
		QMutexLocker locker1(&m_mutex1);
		pw_thread_loop_lock(m_data->loop);
		res = qpwgraph_create_object(this,
			"adapter", PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, &props->dict);
		pw_thread_loop_unlock(m_data->loop);
	}
	pw_properties_free(props);

	if (res < 0) {
		qpwgraph_save_mix(node_name, QJsonObject());
		return QString::fromLocal8Bit(::strerror(-res));
	}

	return QString();
}


QString qpwgraph_pipewire::destroyMix ( uint node_id )
{
	if (m_data == nullptr)
		return tr("Not connected to PipeWire.");

	QString node_name;
	pw_thread_loop_lock(m_data->loop);
	const Node *node = findNode(node_id);
	const struct pw_node_info *info = (node && node->p
		? static_cast<const struct pw_node_info *> (node->p->info) : nullptr);
	// Only the ones we've made...
	if (info && info->props && spa_dict_lookup(info->props, MIX_NODE_KEY)) {
		node_name = QString::fromUtf8(
			spa_dict_lookup(info->props, PW_KEY_NODE_NAME));
		pw_registry_destroy(m_data->registry, node_id);
	}
	pw_thread_loop_unlock(m_data->loop);

	return (node_name.isEmpty()
		? QString() : qpwgraph_save_mix(node_name, QJsonObject()));
}


// Peak level metering, one tiny capture stream for each node.
void qpwgraph_pipewire::setMeters ( const QSet<uint>& node_ids )
{
	if (m_data == nullptr)
		return;

	const QList<uint>& keys = m_meters.keys();
	const QSet<uint> old_ids(keys.begin(), keys.end());
	if (old_ids == node_ids)
		return;

	pw_thread_loop_lock(m_data->loop);

	for (const uint node_id : old_ids - node_ids) {
		Meter *meter = m_meters.take(node_id);
		pw_stream_destroy(meter->stream);
		delete meter;
	}

	for (const uint node_id : node_ids - old_ids) {
		const Node *node = findNode(node_id);
		const struct pw_node_info *info = (node && node->p
			? static_cast<const struct pw_node_info *> (node->p->info) : nullptr);
		const char *serial = (info && info->props
			? spa_dict_lookup(info->props, PW_KEY_OBJECT_SERIAL) : nullptr);
		if (serial == nullptr)
			continue;
		const QByteArray& media_class
			= spa_dict_lookup(info->props, PW_KEY_MEDIA_CLASS);
		// Never keep devices awake nor hold the graph back...
		struct pw_properties *props = pw_properties_new(
			PW_KEY_MEDIA_TYPE, "Audio",
			PW_KEY_MEDIA_CATEGORY, "Capture",
			PW_KEY_NODE_NAME, METER_NODE_NAME,
			PW_KEY_TARGET_OBJECT, serial,
			PW_KEY_STREAM_MONITOR, "true",
			PW_KEY_STREAM_CAPTURE_SINK,
				media_class.contains("Sink") ? "true" : "false",
			PW_KEY_NODE_PASSIVE, "true",
			"node.async", "true",
			"node.dont-fallback", "true",
			"state.restore-props", "false",
			"state.restore-target", "false",
			"resample.peaks", "true",
			nullptr);
		Meter *meter = new Meter();
		meter->stream = pw_stream_new(m_data->core, METER_NODE_NAME, props);
		if (meter->stream == nullptr) {
			delete meter;
			continue;
		}
		pw_stream_add_listener(meter->stream,
			&meter->listener, &qpwgraph_meter_events, meter);
		uint8_t buffer[1024];
		struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
		struct spa_audio_info_raw format;
		spa_zero(format);
		format.format = SPA_AUDIO_FORMAT_F32;
		format.rate = 25;
		format.channels = 1;
		format.position[0] = SPA_AUDIO_CHANNEL_MONO;
		const struct spa_pod *params[]
			= { spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &format) };
		pw_stream_connect(meter->stream, PW_DIRECTION_INPUT, PW_ID_ANY,
			pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT
				| PW_STREAM_FLAG_DONT_RECONNECT
				| PW_STREAM_FLAG_MAP_BUFFERS), params, 1);
		m_meters.insert(node_id, meter);
	}

	pw_thread_loop_unlock(m_data->loop);
}


// Get the highest peak since last time.
float qpwgraph_pipewire::meterLevel ( uint node_id ) const
{
	Meter *meter = m_meters.value(node_id, nullptr);
	return (meter ? meter->peak.exchange(0.0f) : 0.0f);
}


// Node status and timing, as of the last processing cycle.
QList<qpwgraph_pipewire::Stats> qpwgraph_pipewire::stats (void) const
{
	QList<Stats> list;

	if (m_data == nullptr)
		return list;

	pw_thread_loop_lock(m_data->loop);

	foreach (const Object *object, m_objects) {
		if (object->type != Object::Node || object->p == nullptr)
			continue;
		const Node *node = static_cast<const Node *> (object);
		const struct pw_node_info *info
			= static_cast<const struct pw_node_info *> (node->p->info);
		if (info == nullptr)
			continue;
		Stats stats;
		// Not running anymore if there's no recent news...
		if (node->node_stats_age.isValid()
			&& node->node_stats_age.elapsed() < 3000)
			stats = node->node_stats;
		stats.id = node->id;
		stats.name = node->node_name;
		if (!node->media_name.isEmpty() && node->media_name != node->node_name)
			stats.name += " - " + node->media_name;
		switch (info->state) {
		case PW_NODE_STATE_ERROR:
			stats.state = tr("Error");
			if (info->error)
				stats.state += ": " + QString::fromUtf8(info->error);
			break;
		case PW_NODE_STATE_CREATING:
			stats.state = tr("Creating");
			break;
		case PW_NODE_STATE_SUSPENDED:
			stats.state = tr("Suspended");
			break;
		case PW_NODE_STATE_IDLE:
			stats.state = tr("Idle");
			break;
		case PW_NODE_STATE_RUNNING:
			stats.state = tr("Running");
			break;
		}
		if (info->state != PW_NODE_STATE_SUSPENDED)
			stats.format = node->node_format;
		list.append(stats);
	}

	pw_thread_loop_unlock(m_data->loop);

	return list;
}


void qpwgraph_pipewire::setProfiling ( bool on )
{
	if (m_data == nullptr)
		return;

	pw_thread_loop_lock(m_data->loop);
	if (m_data->profiler) {
		if (on)
			m_data->profiler->create_proxy(this);
		else
			m_data->profiler->destroy_proxy();
	}
	pw_thread_loop_unlock(m_data->loop);
}


// PipeWire run-time settings.
QString qpwgraph_pipewire::setting ( const QString& key ) const
{
	if (m_data == nullptr)
		return QString();

	pw_thread_loop_lock(m_data->loop);
	const QString value
		= (m_data->settings ? m_data->settings->values.value(key) : QString());
	pw_thread_loop_unlock(m_data->loop);

	return value;
}


void qpwgraph_pipewire::setSetting ( const QString& key, const QString& value )
{
	if (m_data == nullptr)
		return;

	pw_thread_loop_lock(m_data->loop);
	if (m_data->settings && m_data->settings->p)
		pw_metadata_set_property(
			(struct pw_metadata *)m_data->settings->p->proxy, PW_ID_CORE,
			key.toUtf8().constData(), nullptr, value.toUtf8().constData());
	pw_thread_loop_unlock(m_data->loop);
}


// Special port-type colors defaults (static).
void qpwgraph_pipewire::resetPortTypeColors ( qpwgraph_canvas *canvas )
{
	if (canvas) {
		canvas->setPortTypeColor(
			qpwgraph_pipewire::audioPortType(),
			QColor(Qt::darkGreen).darker(120));
		canvas->setPortTypeColor(
			qpwgraph_pipewire::midiPortType(),
			QColor(Qt::darkRed).darker(120));
		canvas->setPortTypeColor(
			qpwgraph_pipewire::videoPortType(),
			QColor(Qt::darkCyan).darker(120));
		canvas->setPortTypeColor(
			qpwgraph_pipewire::otherPortType(),
			QColor(Qt::darkYellow).darker(120));
	}
}


// Node/port renaming method (virtual override).
void qpwgraph_pipewire::renameItem (
	qpwgraph_item *item, const QString& name )
{
	// TODO: ?...
	//

	qpwgraph_sect::renameItem(item, name);
}


// PipeWire client data struct access.
//
qpwgraph_pipewire::Data *qpwgraph_pipewire::data (void) const
{
	return m_data;
}


// Object methods.
//
qpwgraph_pipewire::Object *qpwgraph_pipewire::findObject ( uint id ) const
{
	return m_objectids.value(id, nullptr);
}


void qpwgraph_pipewire::addObject ( uint id, Object *object )
{
	// Profiling has a cost, so it's only started on demand...
	if (object->type != Object::Profiler)
		object->create_proxy(this);

	m_objectids.insert(id, object);
	m_objects.append(object);
}


void qpwgraph_pipewire::removeObject ( uint id )
{
	Object *object = findObject(id);
	if (object == nullptr)
		return;

	m_objectids.remove(id);
	m_objects.removeAll(object);

	if (object->type == Object::Node)
		destroyNode(static_cast<Node *> (object));
	else
	if (object->type == Object::Port)
		destroyPort(static_cast<Port *> (object));
	else
	if (object->type == Object::Link)
		destroyLink(static_cast<Link *> (object));
	else {
		if (m_data && m_data->metadata == object)
			m_data->metadata = nullptr;
		if (m_data && m_data->settings == object)
			m_data->settings = nullptr;
		if (m_data && m_data->profiler == object)
			m_data->profiler = nullptr;
		delete object;
	}
}


void qpwgraph_pipewire::clearObjects (void)
{
	qDeleteAll(m_objects);
	m_objects.clear();
	m_objectids.clear();
}


void qpwgraph_pipewire::removeObjectEx ( uint id )
{
	QMutexLocker locker2(&m_mutex2);

	removeObject(id);
}


void qpwgraph_pipewire::addObjectEx ( uint id, Object *object )
{
	QMutexLocker locker2(&m_mutex2);

	addObject(id, object);
}


// Node methods.
//
qpwgraph_pipewire::Node *qpwgraph_pipewire::findNode ( uint node_id ) const
{
	Node *node = static_cast<Node *> (findObject(node_id));
	return (node && node->type == Object::Node ? node : nullptr);
}


qpwgraph_pipewire::Node *qpwgraph_pipewire::createNode (
	uint node_id,
	const QString& node_name,
	const QString& node_nick,
	qpwgraph_item::Mode node_mode,
	uint node_type )
{
	Node *node = new Node(node_id);
	node->node_name = node_name;
	node->node_nick = node_nick;
	node->node_mode = node_mode;
	node->node_type = Node::NodeType(node_type);
	node->node_mode2 = node_mode;
	node->node_icon = qpwgraph_icon(":/images/itemPipewire.png");
	node->node_changed = false;
	node->node_ready = false;
	node->name_num = 0;
	node->node_volume = -1.0f;
	node->node_muted = false;


	Data::NodeNames *node_names = nullptr;
	if (m_data)
		node_names = m_data->node_names;
	if (node_names) {
		const Node::NameKey name_key(node);
		Data::NodeNames::Iterator name_iter
			= node_names->find(name_key, node->name_num);
		while (name_iter != node_names->end())
			name_iter = node_names->find(name_key, ++(node->name_num));
		node_names->insert(name_key, node->name_num);
	}

	addObjectEx(node_id, node);

	return node;
}


void qpwgraph_pipewire::destroyNode ( Node *node )
{
	Data::NodeNames *node_names = nullptr;
	if (m_data)
		node_names = m_data->node_names;
	if (node_names)
		node_names->remove(Node::NameKey(node), node->name_num);

	foreach (const Port *port, node->node_ports)
		removeObject(port->id);

	node->node_ports.clear();

	delete node;
}


// Port methods.
//
qpwgraph_pipewire::Port *qpwgraph_pipewire::findPort ( uint port_id ) const
{
	Port *port = static_cast<Port *> (findObject(port_id));
	return (port && port->type == Object::Port ? port : nullptr);
}


qpwgraph_pipewire::Port *qpwgraph_pipewire::createPort (
	uint port_id,
	uint node_id,
	const QString& port_name,
	qpwgraph_item::Mode port_mode,
	uint port_type,
	uint port_flags )
{
	Node *node = findNode(node_id);
	if (node == nullptr)
		return nullptr;

	Port *port = new Port(port_id);
	port->node_id = node_id;
	port->port_name = port_name;
	port->port_mode = port_mode;
	port->port_type = port_type;
	port->port_flags = Port::Flags(port_flags);

	if (port->port_type == midi2PortType())
		port->port_type =  midiPortType();	// FIXME: legacy aliasing!...

	if ((node->node_mode2 & port_mode) == qpwgraph_item::None)
		node->node_mode2 = qpwgraph_item::Duplex;

	node->node_ports.append(port);
	node->node_changed = true;

	addObjectEx(port_id, port);

	return port;
}


void qpwgraph_pipewire::destroyPort ( Port *port )
{
	Node *node = findNode(port->node_id);
	if (node == nullptr)
		return;

	foreach (const Link *link, port->port_links)
		removeObject(link->id);

	port->port_links.clear();
	node->node_ports.removeAll(port);
	node->node_changed = true;

	delete port;
}


// Link methods.
//
qpwgraph_pipewire::Link *qpwgraph_pipewire::findLink ( uint link_id ) const
{
	Link *link = static_cast<Link *> (findObject(link_id));
	return (link && link->type == Object::Link ? link : nullptr);
}


qpwgraph_pipewire::Link *qpwgraph_pipewire::createLink (
	uint link_id, uint port1_id, uint port2_id )
{
	Port *port1 = findPort(port1_id);
	if (port1 == nullptr)
		return nullptr;
	if ((port1->port_mode & qpwgraph_item::Output) == 0)
		return nullptr;

	Port *port2 = findPort(port2_id);
	if (port2 == nullptr)
		return nullptr;
	if ((port2->port_mode & qpwgraph_item::Input) == 0)
		return nullptr;

	Link *link = new Link(link_id);
	link->port1_id = port1_id;
	link->port2_id = port2_id;

	port1->port_links.append(link);

	addObjectEx(link_id, link);

	return link;
}


void qpwgraph_pipewire::destroyLink ( Link *link )
{
	Port *port = findPort(link->port1_id);
	if (port == nullptr)
		return;

	port->port_links.removeAll(link);

	delete link;
}


// Special node finder...
qpwgraph_node *qpwgraph_pipewire::findNode (
	uint node_id, qpwgraph_item::Mode node_mode ) const
{
	const uint node_type = qpwgraph_pipewire::nodeType();
	qpwgraph_node *node = qpwgraph_sect::findNode(node_id, node_mode, node_type);
	if (node == nullptr)
		node = qpwgraph_sect::findNode(node_id, qpwgraph_item::Duplex, node_type);

	return node;
}


// Remote name accessors.
void qpwgraph_pipewire::setRemoteName ( const QString& remote_name )
{
	m_remote_name = remote_name;
}


const QString& qpwgraph_pipewire::remoteName (void) const
{
	return m_remote_name;
}


// end of qpwgraph_pipewire.cpp
