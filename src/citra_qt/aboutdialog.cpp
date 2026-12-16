// Copyright 2017-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <QIcon>
#include "aboutdialog.h"
#include "common/scm_rev.h"
#include "ui_aboutdialog.h"

AboutDialog::AboutDialog(QWidget* parent)
    : QDialog(parent, Qt::WindowTitleHint | Qt::WindowCloseButtonHint | Qt::WindowSystemMenuHint),
      ui(std::make_unique<Ui::AboutDialog>()) {
    ui->setupUi(this);
    ui->labelBuildInfo->setText(ui->labelBuildInfo->text().arg(
        QString::fromUtf8(Common::g_build_fullname), QString::fromUtf8(Common::g_scm_branch),
        QString::fromUtf8(Common::g_scm_desc), QString::fromUtf8(Common::g_build_date).left(10),
        QString::fromUtf8(Common::g_build_variant)));

    // Mark this build as an unofficial fork so users don't report its issues upstream.
    setWindowTitle(tr("About Azahar (unofficial fork)"));
    ui->labelAbout->setText(
        ui->labelAbout->text().replace(
            QStringLiteral("</body>"),
            QStringLiteral("<p style=\"margin-top:12px;\"><span style=\"font-size:11pt;\">") +
                tr("<b>Unofficial fork:</b> this build adds LSFG-VK / Lossless Scaling "
                   "integration, extra MSAA levels and built-in post-processing shaders. "
                   "It is not made or supported by the Azahar team; please do not report "
                   "its problems to them. Source: "
                   "<a href=\"https://github.com/endegraaf/azahar/tree/lsfg-vk-builtin\">"
                   "github.com/endegraaf/azahar</a>") +
                QStringLiteral("</span></p></body>")));
    ui->labelAbout->setOpenExternalLinks(true);
}

AboutDialog::~AboutDialog() = default;
