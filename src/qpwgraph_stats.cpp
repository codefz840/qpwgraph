// qpwgraph_stats.cpp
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

#include "qpwgraph_stats.h"

#include "qpwgraph_pipewire.h"

#include <QAbstractItemView>
#include <QComboBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QRegularExpression>
#include <QTimer>
#include <QTreeWidget>

#include <algorithm>


//----------------------------------------------------------------------------
// qpwgraph_stats -- PipeWire status and performance view widget.

// Constructor.
qpwgraph_stats::qpwgraph_stats ( QWidget *parent )
	: QWidget(parent)
{
	QHBoxLayout *settings_layout = new QHBoxLayout();
	settings_layout->setSpacing(8);

	const auto new_combo = [&](const QString& text, const char *key) {
		QComboBox *combo = new QComboBox();
		combo->setToolTip(tr("Applies to everything, until PipeWire is restarted"));
		combo->setSizeAdjustPolicy(QComboBox::AdjustToContents);
		QLabel *label = new QLabel(text);
		label->setBuddy(combo);
		settings_layout->addWidget(label);
		settings_layout->addWidget(combo);
		QObject::connect(combo, QOverload<int>::of(&QComboBox::activated),
			this, [this, combo, key](int index) {
				if (m_pipewire)
					m_pipewire->setSetting(key, combo->itemData(index).toString());
			});
		return combo;
	};
	m_rates = new_combo(tr("Sample rate:"), "clock.force-rate");
	settings_layout->addSpacing(16);
	m_quantums = new_combo(tr("Buffer size:"), "clock.force-quantum");
	settings_layout->addStretch();

	m_nodes = new QTreeWidget();
	m_nodes->setAccessibleName(tr("Status"));
	m_nodes->setRootIsDecorated(false);
	m_nodes->setUniformRowHeights(true);
	m_nodes->setHeaderLabels({ tr("Node"), tr("State"), tr("Format"),
		tr("Latency"), tr("Wait"), tr("Busy"), tr("Load"), tr("Xruns") });
	m_nodes->headerItem()->setToolTip(3, tr("Buffer size / sample rate"));
	m_nodes->headerItem()->setToolTip(4,
		tr("Time from being ready to actually start processing"));
	m_nodes->headerItem()->setToolTip(5, tr("Time spent processing"));
	m_nodes->headerItem()->setToolTip(6,
		tr("Processing time out of the whole cycle"));
	m_nodes->headerItem()->setToolTip(7,
		tr("Times that processing was not done in time"));
	m_nodes->header()->setStretchLastSection(false);
	m_nodes->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
	m_nodes->header()->setSectionResizeMode(0, QHeaderView::Stretch);

	QVBoxLayout *layout = new QVBoxLayout(this);
	layout->setContentsMargins(16, 8, 16, 16);
	layout->addLayout(settings_layout);
	layout->addWidget(m_nodes, 1);

	setFocusProxy(m_nodes);

	m_timer = new QTimer(this);
	QObject::connect(m_timer, &QTimer::timeout, this, &qpwgraph_stats::refresh);
}


void qpwgraph_stats::setPipewire ( qpwgraph_pipewire *pipewire )
{
	m_pipewire = pipewire;
}


void qpwgraph_stats::showEvent ( QShowEvent *event )
{
	QWidget::showEvent(event);

	refresh();
	m_timer->start(1000);
}


void qpwgraph_stats::hideEvent ( QHideEvent *event )
{
	QWidget::hideEvent(event);

	m_timer->stop();
	if (m_pipewire)
		m_pipewire->setProfiling(false);
}


void qpwgraph_stats::refresh (void)
{
	if (m_pipewire == nullptr)
		return;

	m_pipewire->setProfiling(true);

	QList<int> rates({ 44100, 48000, 96000 });
	QRegularExpressionMatchIterator iter = QRegularExpression("\\d+")
		.globalMatch(m_pipewire->setting("clock.allowed-rates"));
	while (iter.hasNext())
		rates.append(iter.next().captured().toInt());
	updateSetting(m_rates, "clock.force-rate", rates);

	QList<int> quantums;
	const int max_quantum = m_pipewire->setting("clock.max-quantum").toInt();
	for (int quantum = 32; quantum <= qMin(max_quantum, 8192); quantum *= 2)
		quantums.append(quantum);
	updateSetting(m_quantums, "clock.force-quantum", quantums);

	// Drivers go first, right before the nodes they drive...
	QList<qpwgraph_pipewire::Stats> stats = m_pipewire->stats();
	std::sort(stats.begin(), stats.end(),
		[](const qpwgraph_pipewire::Stats& s1, const qpwgraph_pipewire::Stats& s2) {
			if (s1.driver_id != s2.driver_id)
				return s2.driver_id == 0
					|| (s1.driver_id != 0 && s1.driver_id < s2.driver_id);
			const bool d1 = (s1.id == s1.driver_id);
			const bool d2 = (s2.id == s2.driver_id);
			if (d1 != d2)
				return d1;
			const int diff = s1.name.compare(s2.name, Qt::CaseInsensitive);
			return (diff ? diff < 0 : s1.id < s2.id);
		});

	while (m_nodes->topLevelItemCount() > stats.count())
		delete m_nodes->takeTopLevelItem(m_nodes->topLevelItemCount() - 1);

	for (int i = 0; i < stats.count(); ++i) {
		const qpwgraph_pipewire::Stats& s = stats.at(i);
		QTreeWidgetItem *item = m_nodes->topLevelItem(i);
		if (item == nullptr) {
			item = new QTreeWidgetItem(m_nodes);
			for (int j = 3; j < m_nodes->columnCount(); ++j)
				item->setTextAlignment(j, Qt::AlignRight | Qt::AlignVCenter);
		}
		const bool running = (s.driver_id != 0 && s.rate > 0 && s.quantum > 0);
		const double cycle = (running ? 1000000.0 * s.quantum / s.rate : 0.0);
		const QString indent
			= (running && s.id != s.driver_id ? QString(4, ' ') : QString());
		item->setText(0, indent + s.name.simplified());
		item->setToolTip(0, s.name);
		item->setText(1, s.state);
		item->setToolTip(1, s.state);
		item->setText(2, s.format);
		item->setText(3, running ? QString("%1 / %2 = %3 ms").arg(s.quantum)
			.arg(s.rate).arg(cycle / 1000.0, 0, 'f', 1) : QString());
		item->setText(4, running
			? QString("%1 \u00b5s").arg(s.wait, 0, 'f', 0) : QString());
		item->setText(5, running
			? QString("%1 \u00b5s").arg(s.busy, 0, 'f', 0) : QString());
		item->setText(6, running
			? QString("%1%").arg(100.0 * s.busy / cycle, 0, 'f', 1) : QString());
		item->setText(7, running && s.xruns >= 0
			? QString::number(s.xruns) : QString());
	}
}


void qpwgraph_stats::updateSetting (
	QComboBox *combo, const char *key, QList<int> values )
{
	// Not while there's someone choosing...
	if (combo->view()->isVisible())
		return;

	const QString& value = m_pipewire->setting(key);
	combo->setEnabled(!value.isEmpty());

	const int current = value.toInt();
	values.append(0);
	values.append(current);
	std::sort(values.begin(), values.end());
	values.erase(std::unique(values.begin(), values.end()), values.end());

	QList<int> old_values;
	for (int i = 0; i < combo->count(); ++i)
		old_values.append(combo->itemData(i).toInt());
	if (old_values != values) {
		combo->clear();
		for (const int v : values)
			combo->addItem(v > 0 ? QString::number(v) : tr("Automatic"), v);
	}

	combo->setCurrentIndex(combo->findData(current));
}


// end of qpwgraph_stats.cpp
