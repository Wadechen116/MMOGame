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
    QPointF selectedPosition() const;
    void attack();
    void pickup();
    void stopActions();
protected:
    void paintEvent(QPaintEvent*) override;
    void keyPressEvent(QKeyEvent*) override;
    void keyReleaseEvent(QKeyEvent*) override;
    void focusOutEvent(QFocusEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseDoubleClickEvent(QMouseEvent*) override;
    void wheelEvent(QWheelEvent*) override;
private:
    QPointF screen(QPointF) const;
    QPointF world(QPointF) const;
    void tick();
    GameSession& session_;
    QTimer timer_,inputTimer_;
    QElapsedTimer elapsed_;
    QSet<int> keys_;
    qint64 lastMove_ = 0,lastAttack_ = -1000;
    uint32_t selected_ = 0;
    QPointF destination_;
    bool walking_ = false;
    qreal tileSize_ = 32;
};
} // namespace mmo::qtclient
