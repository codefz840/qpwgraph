// qpwgraph_stats.h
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

#ifndef __qpwgraph_stats_h
#define __qpwgraph_stats_h

#include <QPointer>
#include <QWidget>

class qpwgraph_pipewire;

class QComboBox;
class QTimer;
class QTreeWidget;


//----------------------------------------------------------------------------
// qpwgraph_stats -- PipeWire status and performance view widget.

class qpwgraph_stats : public QWidget
{
	Q_OBJECT

public:

	// Constructor.
	qpwgraph_stats(QWidget *parent = nullptr);

	void setPipewire(qpwgraph_pipewire *pipewire);

protected:

	// Only at work while there's someone to look at it.
	void showEvent(QShowEvent *event) override;
	void hideEvent(QHideEvent *event) override;

	void refresh();

	void updateSetting(QComboBox *combo, const char *key, QList<int> values);

private:

	QPointer<qpwgraph_pipewire> m_pipewire;

	QComboBox *m_rates;
	QComboBox *m_quantums;
	QTreeWidget *m_nodes;
	QTimer *m_timer;
};


#endif	// __qpwgraph_stats_h

// end of qpwgraph_stats.h
