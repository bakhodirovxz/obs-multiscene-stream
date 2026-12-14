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

#include "error-dialog.hpp"

#include "../logger.hpp"

#include <obs-module.h>

#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QStyle>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

static QString mtext(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

ErrorDialog::ErrorDialog(QWidget *parent) : QDialog(parent)
{
	setAttribute(Qt::WA_DeleteOnClose);
	setModal(false);
	setWindowFlag(Qt::WindowContextHelpButtonHint, false);
	resize(720, 520);

	auto *outer = new QVBoxLayout(this);

	auto *header = new QHBoxLayout();
	auto *icon = new QLabel(this);
	icon->setPixmap(style()->standardIcon(QStyle::SP_MessageBoxCritical).pixmap(32, 32));
	icon->setAlignment(Qt::AlignTop);
	header->addWidget(icon);
	summary_label_ = new QLabel(this);
	summary_label_->setWordWrap(true);
	summary_label_->setTextInteractionFlags(Qt::TextSelectableByMouse);
	QFont bold = summary_label_->font();
	bold.setBold(true);
	summary_label_->setFont(bold);
	header->addWidget(summary_label_, 1);
	outer->addLayout(header);

	auto *hint = new QLabel(mtext("ErrorDialog.Hint"), this);
	hint->setWordWrap(true);
	outer->addWidget(hint);

	report_edit_ = new QPlainTextEdit(this);
	report_edit_->setReadOnly(true);
	report_edit_->setLineWrapMode(QPlainTextEdit::WidgetWidth);
	// the OBS theme sets fonts by stylesheet, which beats setFont(): pin a
	// monospace family the same way so the report columns stay aligned
	QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
	report_edit_->setStyleSheet(QStringLiteral("font-family: \"%1\";").arg(mono.family()));
	outer->addWidget(report_edit_, 1);

	auto *buttons = new QDialogButtonBox(this);
	copy_button_ = buttons->addButton(mtext("ErrorDialog.Copy"), QDialogButtonBox::ActionRole);
	QPushButton *folder = buttons->addButton(mtext("ErrorDialog.OpenLogFolder"), QDialogButtonBox::ActionRole);
	QPushButton *close = buttons->addButton(QDialogButtonBox::Close);
	close->setText(mtext("ErrorDialog.Close"));
	outer->addWidget(buttons);

	connect(copy_button_, &QPushButton::clicked, this, &ErrorDialog::copyToClipboard);
	connect(folder, &QPushButton::clicked, this, &ErrorDialog::openLogFolder);
	connect(close, &QPushButton::clicked, this, &QDialog::close);
}

void ErrorDialog::setReport(const QString &output_name, const QString &summary, const QString &report)
{
	setWindowTitle(mtext("ErrorDialog.Title").arg(output_name));
	summary_label_->setText(summary);
	report_edit_->setPlainText(report);
	copy_button_->setText(mtext("ErrorDialog.Copy"));
}

void ErrorDialog::copyToClipboard()
{
	QApplication::clipboard()->setText(report_edit_->toPlainText());
	copy_button_->setText(mtext("ErrorDialog.Copied"));
	QTimer::singleShot(2000, this, [this]() { copy_button_->setText(mtext("ErrorDialog.Copy")); });
}

void ErrorDialog::openLogFolder()
{
	QString dir = QString::fromStdString(mss_log::directory());
	if (!dir.isEmpty())
		QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
}
