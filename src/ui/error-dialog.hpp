/*
obs-multiscene-stream
Copyright (C) 2026 obs-multiscene-stream contributors

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#pragma once

#include <QDialog>

class QLabel;
class QPlainTextEdit;
class QPushButton;

// Non-modal window with a detailed, selectable and copyable error report
// (English, technical). One per output card; a new error replaces the text.
class ErrorDialog : public QDialog {
	Q_OBJECT

public:
	explicit ErrorDialog(QWidget *parent = nullptr);

	void setReport(const QString &output_name, const QString &summary, const QString &report);

private:
	void copyToClipboard();
	void openLogFolder();

	QLabel *summary_label_ = nullptr;
	QPlainTextEdit *report_edit_ = nullptr;
	QPushButton *copy_button_ = nullptr;
};
