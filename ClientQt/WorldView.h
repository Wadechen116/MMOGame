#pragma once

#include "GameSession.h"
#include <QElapsedTimer>
#include <QSet>
#include <QWidget>

namespace mmo::qtclient {
class WorldView : public QWidget {
public:
    explicit WorldView(GameSession& session,QWidget* parent = nullptr);
    uint32_t selectedMonster() const { return selected_; }
    uint32_t selectedTownNpc() const;
    bool approachTownNpc(uint32_t npcId);
    QPointF selectedPosition() const;
    void attack();
    void skill(unsigned slot);
    void pickup();
    void stopActions();
    QPointF projectWorld(QPointF p) const { return screen(p); }
    QPointF unprojectScreen(QPointF p) const { return world(p); }
    qreal cameraYaw() const { return yaw_; }
    qreal cameraTilt() const { return tilt_; }
    bool isRunning() const { return running_; }
    qreal facingAngle() const { return facing_; }
    bool hasMoveDestination() const { return walking_; }
    QString mapTitle() const;
protected:
    void paintEvent(QPaintEvent*) override;
    void keyPressEvent(QKeyEvent*) override;
    void keyReleaseEvent(QKeyEvent*) override;
    void focusOutEvent(QFocusEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseMoveEvent(QMouseEvent*) override;
    void mouseReleaseEvent(QMouseEvent*) override;
    void mouseDoubleClickEvent(QMouseEvent*) override;
    void wheelEvent(QWheelEvent*) override;
private:
    QPointF screen(QPointF) const;
    QPointF screen(QPointF point,QPointF camera) const;
    QPointF world(QPointF) const;
    QPointF world(QPointF point,QPointF camera) const;
    QRectF nearbyBounds() const;
    void tick();
    GameSession& session_;
    QTimer timer_,inputTimer_;
    QElapsedTimer elapsed_;
    QSet<int> keys_;
    qint64 lastMove_ = 0,lastAttack_ = -1000;
    uint32_t selected_ = 0;
    uint32_t selectedNpc_ = 0;
    uint32_t navigationNpc_ = 0;
    QVector<QPointF> npcRoute_;
    uint32_t facingSession_ = 0;
    QPointF destination_;
    bool walking_ = false;
    qreal tileSize_ = 32;
    qreal tilt_ = 0.65;
    qreal yaw_ = 0, facing_ = 1.5707963267948966, targetFacing_ = 1.5707963267948966;
    bool running_ = true, rotating_ = false, groundHeld_ = false, moving_ = false;
    QPointF mousePosition_;
    QPointF progressOrigin_;
    qint64 lastProgress_ = 0;
    void setDestination(QPointF);
    bool cityStepAllowed(QPointF from,QPointF to) const;
};
} // namespace mmo::qtclient
