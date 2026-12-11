// Copyright 2019-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <QColorDialog>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QListView>
#include "citra_qt/configuration/configuration_shared.h"
#include "citra_qt/configuration/configure_enhancements.h"
#include "common/settings.h"
#include "ui_configure_enhancements.h"
#ifdef _WIN32
#include "citra_qt/util/lossless_scaling_win.h"
#endif
#ifdef ENABLE_OPENGL
#include "video_core/renderer_opengl/post_processing_opengl.h"
#endif

ConfigureEnhancements::ConfigureEnhancements(QWidget* parent)
    : QWidget(parent), ui(std::make_unique<Ui::ConfigureEnhancements>()) {
    ui->setupUi(this);

    SetupPerGameUI();
    SetConfiguration();

    const auto graphics_api = Settings::GetWorkingGraphicsAPI();
    const bool hardware_graphics = graphics_api != Settings::GraphicsAPI::Software;
    ui->resolution_factor_combobox->setEnabled(hardware_graphics);
    ui->antialiasing_combobox->setEnabled(hardware_graphics);
    ui->builtin_frame_gen_combobox->setEnabled(graphics_api == Settings::GraphicsAPI::Vulkan);

#ifndef ENABLE_NCNN_RIFE
    if (QListView* fg_view = qobject_cast<QListView*>(ui->builtin_frame_gen_combobox->view())) {
        const int base = Settings::IsConfiguringGlobal() ? 0 : 1; // offset for "Use global"
        for (int idx : {base + 4, base + 5}) {
            if (idx < ui->builtin_frame_gen_combobox->count()) {
                fg_view->setRowHidden(idx, true);
                ui->builtin_frame_gen_combobox->setItemData(idx, 0, Qt::UserRole - 1);
            }
        }
    }
#endif

    if (Settings::IsConfiguringGlobal()) {
        connect(ui->builtin_frame_gen_combobox, qOverload<int>(&QComboBox::currentIndexChanged),
                this, [this](int idx) {
                    if (idx > 0 && ui->toggle_lsfg->isChecked()) {
                        ui->toggle_lsfg->setChecked(false);
                    }
                });
        connect(ui->toggle_lsfg, &QCheckBox::toggled, this, [this](bool checked) {
            if (checked && ui->builtin_frame_gen_combobox->currentIndex() > 0) {
                ui->builtin_frame_gen_combobox->setCurrentIndex(0);
            }
        });
    }

    // Hide MSAAx16 (exceeds hardware color+depth MSAA limit on virtually all consumer GPUs).
    // Hardware Vulkan MSAA 2x/4x/8x is safely clamped at runtime to GPU capabilities.
    QListView* combobox_view = qobject_cast<QListView*>(ui->antialiasing_combobox->view());
    for (int item_index = 0; item_index < ui->antialiasing_combobox->count(); ++item_index) {
        if (Settings::GetAntiAliasingSampleCount(
                static_cast<Settings::AntiAliasingMethod>(item_index)) > 8) {
            combobox_view->setRowHidden(item_index, true);
            ui->antialiasing_combobox->setItemData(item_index, 0, Qt::UserRole - 1);
        }
    }

    connect(ui->render_3d_combobox, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [this](int currentIndex) {
                updateShaders(static_cast<Settings::StereoRenderOption>(currentIndex));
            });

    ui->toggle_preload_textures->setEnabled(ui->toggle_custom_textures->isChecked());
    ui->toggle_async_custom_loading->setEnabled(ui->toggle_custom_textures->isChecked());
    connect(ui->toggle_custom_textures, &QCheckBox::toggled, this, [this] {
        ui->toggle_preload_textures->setEnabled(ui->toggle_custom_textures->isChecked());
        ui->toggle_async_custom_loading->setEnabled(ui->toggle_custom_textures->isChecked());
        if (!ui->toggle_preload_textures->isEnabled())
            ui->toggle_preload_textures->setChecked(false);
    });

    configureLsfgUi();

#if defined(__linux__) && !defined(ANDROID)
    connect(ui->lsfg_dll_browse_button, &QPushButton::clicked, this, [this] {
        const QString start_dir =
            QDir::homePath() + QStringLiteral("/.local/share/Steam/steamapps/common/Lossless Scaling");
        const QString path = QFileDialog::getOpenFileName(
            this, tr("Select Lossless Scaling DLL (lsfg-vk.dll)"),
            QDir(start_dir).exists() ? start_dir : QDir::homePath(),
            tr("DLL Files (*.dll);;All Files (*)"));
        if (!path.isEmpty()) {
            ui->lsfg_dll_path_edit->setText(path);
        }
    });
    connect(ui->lsfg_dll_path_edit, &QLineEdit::textChanged, this,
            [this] { updateLsfgStatus(); });
    updateLsfgStatus();
#elif defined(_WIN32)
    connect(ui->lsfg_dll_browse_button, &QPushButton::clicked, this, [this] {
        const QString detected = LosslessScalingWin::LocateExecutable();
        const QString start_dir =
            !detected.isEmpty() ? QFileInfo(detected).absolutePath() : QDir::homePath();
        const QString path = QFileDialog::getOpenFileName(
            this, tr("Select Lossless Scaling Executable (LosslessScaling.exe)"), start_dir,
            tr("Executable Files (*.exe);;All Files (*)"));
        if (!path.isEmpty()) {
            ui->lsfg_dll_path_edit->setText(QDir::toNativeSeparators(path));
        }
    });
    connect(ui->lsfg_dll_path_edit, &QLineEdit::textChanged, this,
            [this] { updateLsfgStatus(); });
    updateLsfgStatus();
#else
    ui->lsfg_group->setVisible(false);
#endif
}

ConfigureEnhancements::~ConfigureEnhancements() = default;

void ConfigureEnhancements::configureLsfgUi() {
#ifdef _WIN32
    ui->lsfg_group->setTitle(tr("Lossless Scaling (Windows)"));
    ui->toggle_lsfg->setText(tr("Enable Lossless Scaling Integration"));
    ui->toggle_lsfg->setToolTip(tr(
        "<html><head/><body><p>Integrates Azahar with the native Windows <b>Lossless Scaling</b> "
        "app.</p><p>Automatically skips duplicate frames (for smooth 30→60 FPS interpolation), "
        "launches LosslessScaling.exe minimized on game boot, activates scaling (Ctrl+Alt+S, "
        "skipped automatically if AutoScale is enabled for azahar.exe), and turns scaling back off "
        "when stopping a game. Supports per-game overrides.</p></body></html>"));
    ui->widget_lsfg_multiplier->setVisible(false);
    ui->widget_lsfg_flow_scale->setVisible(false);
    ui->toggle_lsfg_performance->setVisible(false);
    ui->lsfg_dll_label->setText(tr("Lossless Scaling"));
    ui->lsfg_dll_path_edit->setPlaceholderText(tr("Auto-detect Steam LosslessScaling.exe"));
    if (!Settings::IsConfiguringGlobal()) {
        ui->lsfg_status_label->setVisible(false);
    }
#endif
}

void ConfigureEnhancements::updateLsfgStatus() {
#ifdef _WIN32
    const auto status = LosslessScalingWin::QueryStatus(ui->lsfg_dll_path_edit->text());
    if (status.custom_path_missing) {
        ui->lsfg_status_label->setStyleSheet(QStringLiteral("color: #c86400;"));
        ui->lsfg_status_label->setText(
            tr("Warning: selected LosslessScaling.exe path does not exist."));
        return;
    }

    const QString mode_note =
        status.auto_scale_enabled ? tr("AutoScale active") : tr("hotkey: Ctrl+Alt+S");
    const QString running_note = status.is_running ? tr(", running") : QString();

    if (!status.exe_path.isEmpty()) {
        ui->lsfg_status_label->setStyleSheet(QStringLiteral("color: #2e8b57;"));
        if (status.using_custom_path) {
            ui->lsfg_status_label->setText(
                tr("Ready: using %1 (%2%3)").arg(status.exe_path, mode_note, running_note));
        } else {
            ui->lsfg_status_label->setText(
                tr("Ready: auto-detected %1 (%2%3)")
                    .arg(status.exe_path, mode_note, running_note));
        }
        return;
    }

    ui->lsfg_status_label->setStyleSheet(QStringLiteral("color: #c86400;"));
    ui->lsfg_status_label->setText(
        tr("LosslessScaling.exe not found. Install Lossless Scaling from Steam or browse to it "
           "above (will fall back to steam://rungameid/993090)."));
#else
    const QString custom_path = ui->lsfg_dll_path_edit->text().trimmed();
    if (!custom_path.isEmpty()) {
        if (QFileInfo::exists(custom_path)) {
            ui->lsfg_status_label->setStyleSheet(QStringLiteral("color: #2e8b57;"));
            ui->lsfg_status_label->setText(tr("Ready: using %1").arg(custom_path));
        } else {
            ui->lsfg_status_label->setStyleSheet(QStringLiteral("color: #c86400;"));
            ui->lsfg_status_label->setText(tr("Warning: selected DLL path does not exist."));
        }
        return;
    }

    const QString home = QDir::homePath();
    const QStringList candidates = {
        home + QStringLiteral("/.local/share/Steam/steamapps/common/Lossless Scaling/lsfg-vk.dll"),
        home + QStringLiteral("/.steam/steam/steamapps/common/Lossless Scaling/lsfg-vk.dll"),
        home + QStringLiteral(
                   "/.var/app/com.valvesoftware.Steam/.local/share/Steam/steamapps/common/Lossless Scaling/lsfg-vk.dll"),
    };
    for (const QString& candidate : candidates) {
        if (QFileInfo::exists(candidate)) {
            ui->lsfg_status_label->setStyleSheet(QStringLiteral("color: #2e8b57;"));
            ui->lsfg_status_label->setText(tr("Ready: auto-detected %1").arg(candidate));
            return;
        }
    }

    ui->lsfg_status_label->setStyleSheet(QStringLiteral("color: #c86400;"));
    ui->lsfg_status_label->setText(
        tr("lsfg-vk.dll not found. In Steam, open Lossless Scaling → Properties → Betas → select "
           "'lsfg-vk', or browse to lsfg-vk.dll above."));
#endif
}

void ConfigureEnhancements::SetConfiguration() {

    if (!Settings::IsConfiguringGlobal()) {
        ConfigurationShared::SetPerGameSetting(ui->resolution_factor_combobox,
                                               &Settings::values.resolution_factor);
        ConfigurationShared::SetPerGameSetting(ui->antialiasing_combobox,
                                               &Settings::values.antialiasing);
        ConfigurationShared::SetPerGameSetting(ui->texture_filter_combobox,
                                               &Settings::values.texture_filter);
        ConfigurationShared::SetHighlight(ui->widget_texture_filter,
                                          !Settings::values.texture_filter.UsingGlobal());
        ConfigurationShared::SetPerGameSetting(ui->builtin_frame_gen_combobox,
                                               &Settings::values.builtin_frame_gen);
        ConfigurationShared::SetHighlight(ui->widget_builtin_frame_gen,
                                          !Settings::values.builtin_frame_gen.UsingGlobal());
        ConfigurationShared::SetPerGameSetting(ui->lsfg_multiplier_combobox,
                                               &Settings::values.lsfg_multiplier);
        ConfigurationShared::SetHighlight(ui->widget_lsfg_multiplier,
                                          !Settings::values.lsfg_multiplier.UsingGlobal());
        ConfigurationShared::SetPerGameSetting(ui->lsfg_flow_scale_combobox,
                                               &Settings::values.lsfg_flow_scale);
        ConfigurationShared::SetHighlight(ui->widget_lsfg_flow_scale,
                                          !Settings::values.lsfg_flow_scale.UsingGlobal());
    } else {
        ui->resolution_factor_combobox->setCurrentIndex(
            Settings::values.resolution_factor.GetValue());
        ui->antialiasing_combobox->setCurrentIndex(
            static_cast<int>(Settings::values.antialiasing.GetValue()));
        ui->texture_filter_combobox->setCurrentIndex(
            static_cast<int>(Settings::values.texture_filter.GetValue()));
        ui->builtin_frame_gen_combobox->setCurrentIndex(
            static_cast<int>(Settings::values.builtin_frame_gen.GetValue()));
        ui->lsfg_multiplier_combobox->setCurrentIndex(
            static_cast<int>(Settings::values.lsfg_multiplier.GetValue()));
        ui->lsfg_flow_scale_combobox->setCurrentIndex(
            static_cast<int>(Settings::values.lsfg_flow_scale.GetValue()));
    }

    ui->render_3d_combobox->setCurrentIndex(
        static_cast<int>(Settings::values.render_3d.GetValue()));
    ui->swap_eyes_3d->setChecked(Settings::values.swap_eyes_3d.GetValue());
    ui->factor_3d->setValue(Settings::values.factor_3d.GetValue());
    ui->mono_rendering_eye->setCurrentIndex(
        static_cast<int>(Settings::values.mono_render_option.GetValue()));
    updateShaders(Settings::values.render_3d.GetValue());
    ui->toggle_linear_filter->setChecked(Settings::values.filter_mode.GetValue());
    ui->use_integer_scaling->setChecked(Settings::values.use_integer_scaling.GetValue());
    ui->toggle_dump_textures->setChecked(Settings::values.dump_textures.GetValue());
    ui->toggle_custom_textures->setChecked(Settings::values.custom_textures.GetValue());
    ui->toggle_preload_textures->setChecked(Settings::values.preload_textures.GetValue());
    ui->toggle_async_custom_loading->setChecked(Settings::values.async_custom_loading.GetValue());
    ui->disable_right_eye_render->setChecked(Settings::values.disable_right_eye_render.GetValue());
    ui->toggle_lsfg->setChecked(Settings::values.use_lsfg.GetValue());
    ui->toggle_lsfg_performance->setChecked(Settings::values.lsfg_performance_mode.GetValue());
#ifdef _WIN32
    ui->lsfg_dll_path_edit->setText(QString::fromStdString(Settings::values.lsfg_exe_path.GetValue()));
#else
    ui->lsfg_dll_path_edit->setText(QString::fromStdString(Settings::values.lsfg_dll_path.GetValue()));
#endif
}

void ConfigureEnhancements::updateShaders(Settings::StereoRenderOption stereo_option) {
    ui->shader_combobox->clear();
    ui->shader_combobox->setEnabled(true);

    if (stereo_option == Settings::StereoRenderOption::Interlaced ||
        stereo_option == Settings::StereoRenderOption::ReverseInterlaced) {
        ui->shader_combobox->addItem(QStringLiteral("Horizontal (builtin)"));
        ui->shader_combobox->setCurrentIndex(0);
        ui->shader_combobox->setEnabled(false);
        return;
    }

    std::string current_shader;
    if (stereo_option == Settings::StereoRenderOption::Anaglyph) {
        ui->shader_combobox->addItem(QStringLiteral("Dubois (builtin)"));
        current_shader = Settings::values.anaglyph_shader_name.GetValue();
    } else {
        ui->shader_combobox->addItem(QStringLiteral("None (builtin)"));
        current_shader = Settings::values.pp_shader_name.GetValue();

        static const QStringList builtin_vk_shaders = {
            QStringLiteral("FXAA (builtin)"),
            QStringLiteral("AMD CAS (builtin)"),
            QStringLiteral("FXAA + AMD CAS (builtin)"),
            QStringLiteral("AMD FSR 1.0 (builtin)"),
            QStringLiteral("3DS LCD Grid (builtin)"),
            QStringLiteral("3DS Color Correction (builtin)"),
        };
        for (const QString& shader : builtin_vk_shaders) {
            ui->shader_combobox->addItem(shader);
            if (current_shader == shader.toStdString()) {
                ui->shader_combobox->setCurrentIndex(ui->shader_combobox->count() - 1);
            }
        }
    }

    if (ui->shader_combobox->currentIndex() < 0) {
        ui->shader_combobox->setCurrentIndex(0);
    }

#ifdef ENABLE_OPENGL
    for (const auto& shader : OpenGL::GetPostProcessingShaderList(
             stereo_option == Settings::StereoRenderOption::Anaglyph)) {
        ui->shader_combobox->addItem(QString::fromStdString(shader));
        if (current_shader == shader)
            ui->shader_combobox->setCurrentIndex(ui->shader_combobox->count() - 1);
    }
#endif
}

void ConfigureEnhancements::RetranslateUI() {
    ui->retranslateUi(this);
    configureLsfgUi();
#if defined(_WIN32) || (defined(__linux__) && !defined(ANDROID))
    updateLsfgStatus();
#endif
}

void ConfigureEnhancements::ApplyConfiguration() {
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.resolution_factor,
                                             ui->resolution_factor_combobox);
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.antialiasing,
                                             ui->antialiasing_combobox);
    Settings::values.render_3d =
        static_cast<Settings::StereoRenderOption>(ui->render_3d_combobox->currentIndex());
    Settings::values.swap_eyes_3d = ui->swap_eyes_3d->isChecked();
    Settings::values.factor_3d = ui->factor_3d->value();
    Settings::values.mono_render_option =
        static_cast<Settings::MonoRenderOption>(ui->mono_rendering_eye->currentIndex());
    const auto render_3d = Settings::values.render_3d.GetValue();
    if (render_3d == Settings::StereoRenderOption::Anaglyph) {
        Settings::values.anaglyph_shader_name =
            ui->shader_combobox->itemText(ui->shader_combobox->currentIndex()).toStdString();
    } else if (render_3d != Settings::StereoRenderOption::Interlaced &&
               render_3d != Settings::StereoRenderOption::ReverseInterlaced) {
        Settings::values.pp_shader_name =
            ui->shader_combobox->itemText(ui->shader_combobox->currentIndex()).toStdString();
    }
    Settings::values.disable_right_eye_render = ui->disable_right_eye_render->isChecked();

    ConfigurationShared::ApplyPerGameSetting(&Settings::values.filter_mode,
                                             ui->toggle_linear_filter, linear_filter);
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.use_integer_scaling,
                                             ui->use_integer_scaling, use_integer_scaling);
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.texture_filter,
                                             ui->texture_filter_combobox);
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.builtin_frame_gen,
                                             ui->builtin_frame_gen_combobox);
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.dump_textures,
                                             ui->toggle_dump_textures, dump_textures);
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.custom_textures,
                                             ui->toggle_custom_textures, custom_textures);
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.preload_textures,
                                             ui->toggle_preload_textures, preload_textures);
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.async_custom_loading,
                                             ui->toggle_async_custom_loading, async_custom_loading);
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.disable_right_eye_render,
                                             ui->disable_right_eye_render,
                                             disable_right_eye_render);
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.use_lsfg, ui->toggle_lsfg,
                                             use_lsfg);
#ifdef _WIN32
    if (Settings::IsConfiguringGlobal()) {
        Settings::values.lsfg_exe_path = ui->lsfg_dll_path_edit->text().trimmed().toStdString();
    }
#else
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.lsfg_multiplier,
                                             ui->lsfg_multiplier_combobox);
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.lsfg_flow_scale,
                                             ui->lsfg_flow_scale_combobox);
    ConfigurationShared::ApplyPerGameSetting(&Settings::values.lsfg_performance_mode,
                                             ui->toggle_lsfg_performance, lsfg_performance_mode);
    if (Settings::IsConfiguringGlobal()) {
        Settings::values.lsfg_dll_path = ui->lsfg_dll_path_edit->text().trimmed().toStdString();
    }
#endif
}

void ConfigureEnhancements::SetupPerGameUI() {
    // Block the global settings if a game is currently running that overrides them
    if (Settings::IsConfiguringGlobal()) {
        ui->widget_resolution->setEnabled(Settings::values.resolution_factor.UsingGlobal());
        ui->widget_antialiasing->setEnabled(Settings::values.antialiasing.UsingGlobal());
        ui->widget_texture_filter->setEnabled(Settings::values.texture_filter.UsingGlobal());
        ui->widget_builtin_frame_gen->setEnabled(Settings::values.builtin_frame_gen.UsingGlobal());
        ui->toggle_linear_filter->setEnabled(Settings::values.filter_mode.UsingGlobal());
        ui->use_integer_scaling->setEnabled(Settings::values.use_integer_scaling.UsingGlobal());
        ui->toggle_dump_textures->setEnabled(Settings::values.dump_textures.UsingGlobal());
        ui->toggle_custom_textures->setEnabled(Settings::values.custom_textures.UsingGlobal());
        ui->toggle_preload_textures->setEnabled(Settings::values.preload_textures.UsingGlobal());
        ui->toggle_async_custom_loading->setEnabled(
            Settings::values.async_custom_loading.UsingGlobal());
        ui->disable_right_eye_render->setEnabled(
            Settings::values.disable_right_eye_render.UsingGlobal());
        ui->toggle_lsfg->setEnabled(Settings::values.use_lsfg.UsingGlobal());
        ui->widget_lsfg_multiplier->setEnabled(Settings::values.lsfg_multiplier.UsingGlobal());
        ui->widget_lsfg_flow_scale->setEnabled(Settings::values.lsfg_flow_scale.UsingGlobal());
        ui->toggle_lsfg_performance->setEnabled(
            Settings::values.lsfg_performance_mode.UsingGlobal());
        return;
    }

    ui->render_3d_combobox->setEnabled(false);
    ui->factor_3d->setEnabled(false);
    ui->mono_rendering_eye->setEnabled(false);

    ui->widget_shader->setVisible(false);
    ui->widget_lsfg_dll->setVisible(false);

    ConfigurationShared::SetColoredTristate(ui->toggle_linear_filter, Settings::values.filter_mode,
                                            linear_filter);
    ConfigurationShared::SetColoredTristate(
        ui->use_integer_scaling, Settings::values.use_integer_scaling, use_integer_scaling);
    ConfigurationShared::SetColoredTristate(ui->toggle_dump_textures,
                                            Settings::values.dump_textures, dump_textures);
    ConfigurationShared::SetColoredTristate(ui->toggle_custom_textures,
                                            Settings::values.custom_textures, custom_textures);
    ConfigurationShared::SetColoredTristate(ui->toggle_preload_textures,
                                            Settings::values.preload_textures, preload_textures);
    ConfigurationShared::SetColoredTristate(ui->toggle_async_custom_loading,
                                            Settings::values.async_custom_loading,
                                            async_custom_loading);
    ConfigurationShared::SetColoredTristate(ui->disable_right_eye_render,
                                            Settings::values.disable_right_eye_render,
                                            disable_right_eye_render);
    ConfigurationShared::SetColoredTristate(ui->toggle_lsfg, Settings::values.use_lsfg, use_lsfg);
    ConfigurationShared::SetColoredTristate(ui->toggle_lsfg_performance,
                                            Settings::values.lsfg_performance_mode,
                                            lsfg_performance_mode);

    ConfigurationShared::SetColoredComboBox(
        ui->resolution_factor_combobox, ui->widget_resolution,
        static_cast<int>(Settings::values.resolution_factor.GetValue(true)));

    ConfigurationShared::SetColoredComboBox(
        ui->antialiasing_combobox, ui->widget_antialiasing,
        static_cast<int>(Settings::values.antialiasing.GetValue(true)));

    ConfigurationShared::SetColoredComboBox(
        ui->texture_filter_combobox, ui->widget_texture_filter,
        static_cast<int>(Settings::values.texture_filter.GetValue(true)));

    ConfigurationShared::SetColoredComboBox(
        ui->builtin_frame_gen_combobox, ui->widget_builtin_frame_gen,
        static_cast<int>(Settings::values.builtin_frame_gen.GetValue(true)));

    ConfigurationShared::SetColoredComboBox(
        ui->lsfg_multiplier_combobox, ui->widget_lsfg_multiplier,
        static_cast<int>(Settings::values.lsfg_multiplier.GetValue(true)));

    ConfigurationShared::SetColoredComboBox(
        ui->lsfg_flow_scale_combobox, ui->widget_lsfg_flow_scale,
        static_cast<int>(Settings::values.lsfg_flow_scale.GetValue(true)));
}
