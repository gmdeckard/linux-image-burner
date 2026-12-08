#include <QApplication>
#include <QStyleFactory>
#include <QDir>
#include <QMessageBox>
#include <unistd.h>
#include "ui/MainWindow.h"

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    
    // Set application properties
    app.setApplicationName("linux-image-burner");
    app.setApplicationVersion("1.1.0");
    app.setOrganizationName("Open Source");
    app.setApplicationDisplayName("Linux Image Burner");
    
    app.setDesktopFileName(QStringLiteral("linux-image-burner"));

    // Privileged work is delegated to burner-helper through pkexec, so the GUI
    // itself should never be root. Running a Qt application as root through
    // sudo also means it writes its configuration into the invoking user's
    // home directory as root, and exposes the whole widget stack to anything
    // it parses. Warn, and keep the safety checks in place either way.
    if (::geteuid() == 0) {
        QMessageBox::warning(nullptr, QStringLiteral("Running as root"),
                             QStringLiteral(
                                 "This application does not need to be run as root and "
                                 "should not be.\n\nStart it as your normal user: it asks "
                                 "for authorization only when it needs to write to a "
                                 "device."));
    }
    
    // Set a modern style
    app.setStyle(QStyleFactory::create("Fusion"));
    
    // Apply dark theme
    QPalette darkPalette;
    darkPalette.setColor(QPalette::Window, QColor(53, 53, 53));
    darkPalette.setColor(QPalette::WindowText, Qt::white);
    darkPalette.setColor(QPalette::Base, QColor(25, 25, 25));
    darkPalette.setColor(QPalette::AlternateBase, QColor(53, 53, 53));
    darkPalette.setColor(QPalette::ToolTipBase, Qt::white);
    darkPalette.setColor(QPalette::ToolTipText, Qt::white);
    darkPalette.setColor(QPalette::Text, Qt::white);
    darkPalette.setColor(QPalette::Button, QColor(53, 53, 53));
    darkPalette.setColor(QPalette::ButtonText, Qt::white);
    darkPalette.setColor(QPalette::BrightText, Qt::red);
    darkPalette.setColor(QPalette::Link, QColor(42, 130, 218));
    darkPalette.setColor(QPalette::Highlight, QColor(42, 130, 218));
    darkPalette.setColor(QPalette::HighlightedText, Qt::black);
    app.setPalette(darkPalette);
    
    MainWindow window;
    window.show();
    
    return app.exec();
}
