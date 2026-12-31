#pragma once

#include "GameSession.h"
#include <QApplication>
#include <QImage>
#include <QLineF>
#include <QMouseEvent>
#include <QWheelEvent>
#include <cmath>

namespace mmo::qtclient::groundtest {
struct Camera { double yaw = 0,tilt = 0.65; int zoom = 32; };
inline void StaticGround(GameSession& session,QPointF origin = {50,50})
{
    session.inGame = true; session.local.hp = session.local.maxHp = 100;
    session.sessionId = session.local.id = 0; // no figure/animation: images share exact static content
    session.local.position = origin;
}
template<class View> bool Configure(View& view,QSize size,const Camera& camera)
{
    view.setAttribute(Qt::WA_DontShowOnScreen,true); view.setFixedSize(size); view.show();
    const QPointF from(160,160),to = from+QPointF(camera.yaw/0.008,(camera.tilt-0.65)/0.003);
    QMouseEvent press(QEvent::MouseButtonPress,from,QPointF(view.mapToGlobal(from.toPoint())),Qt::RightButton,Qt::RightButton,Qt::NoModifier);
    QApplication::sendEvent(&view,&press);
    QMouseEvent move(QEvent::MouseMove,to,QPointF(view.mapToGlobal(to.toPoint())),Qt::NoButton,Qt::RightButton,Qt::NoModifier);
    QApplication::sendEvent(&view,&move);
    QMouseEvent release(QEvent::MouseButtonRelease,to,QPointF(view.mapToGlobal(to.toPoint())),Qt::RightButton,Qt::NoButton,Qt::NoModifier);
    QApplication::sendEvent(&view,&release);
    for (int zoom = 32; zoom != camera.zoom; zoom += camera.zoom > 32 ? 2 : -2) {
        const QPointF center(view.rect().center());
        QWheelEvent wheel(center,QPointF(view.mapToGlobal(center.toPoint())),QPoint(),QPoint(0,camera.zoom > 32 ? 120 : -120),Qt::NoButton,Qt::NoModifier,Qt::NoScrollPhase,false);
        QApplication::sendEvent(&view,&wheel);
    }
    const auto a = view.projectWorld({50,50}),b = view.projectWorld({51,50});
    const double expected = camera.zoom*std::hypot(std::cos(camera.yaw),std::sin(camera.yaw)*camera.tilt);
    return std::abs(view.cameraYaw()-camera.yaw) < 1e-8 && std::abs(view.cameraTilt()-camera.tilt) < 1e-8 &&
        std::abs(QLineF(a,b).length()-expected) < 1e-6;
}
template<class View> QImage Image(View& view,double dpr = 1)
{
    const QSize pixels(int(std::ceil(view.width()*dpr)),int(std::ceil(view.height()*dpr)));
    QImage image(pixels,QImage::Format_ARGB32_Premultiplied); image.setDevicePixelRatio(dpr);
    if (image.isNull()) return image;
    image.fill(Qt::transparent); view.render(&image); return image;
}
inline unsigned Differences(const QImage& a,const QImage& b)
{
    if (a.isNull() || b.isNull() || a.size() != b.size() || a.devicePixelRatio() != b.devicePixelRatio() ||
        a.format() != QImage::Format_ARGB32_Premultiplied || b.format() != QImage::Format_ARGB32_Premultiplied) return unsigned(-1);
    unsigned different = 0; bool leftPainted = false,rightPainted = false;
    for (int y = 0; y < a.height(); ++y) {
        const auto* left = reinterpret_cast<const QRgb*>(a.constScanLine(y));
        const auto* right = reinterpret_cast<const QRgb*>(b.constScanLine(y));
        for (int x = 0; x < a.width(); ++x) {
            different += left[x] != right[x];
            leftPainted = leftPainted || qAlpha(left[x]) != 0;
            rightPainted = rightPainted || qAlpha(right[x]) != 0;
        }
    }
    // Fully opaque coverage is not required: fractional DPR can leave edge pixels.
    return leftPainted && rightPainted ? different : unsigned(-1);
}
} // namespace mmo::qtclient::groundtest
