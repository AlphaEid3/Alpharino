// SPDX-FileCopyrightText: 2017 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "common/network/NetworkManager.hpp"

#include <QNetworkAccessManager>

namespace chatterino {

QThread *NetworkManager::workerThread = nullptr;
QNetworkAccessManager *NetworkManager::accessManager = nullptr;

void NetworkManager::init()
{
    assert(!NetworkManager::workerThread);
    assert(!NetworkManager::accessManager);

    NetworkManager::workerThread = new QThread;
    NetworkManager::workerThread->setObjectName("NetworkWorker");
    NetworkManager::workerThread->start();

    NetworkManager::accessManager = new QNetworkAccessManager;
    NetworkManager::accessManager->moveToThread(NetworkManager::workerThread);
}

void NetworkManager::deinit()
{
    assert(NetworkManager::workerThread);
    assert(NetworkManager::accessManager);

    // Requests that are already queued on the worker still use the access
    // manager, so it has to outlive the worker's event loop.
    QObject::connect(NetworkManager::workerThread, &QThread::finished,
                     NetworkManager::accessManager, &QObject::deleteLater);
    NetworkManager::workerThread->quit();
    NetworkManager::workerThread->wait();
    NetworkManager::accessManager = nullptr;

    NetworkManager::workerThread->deleteLater();
    NetworkManager::workerThread = nullptr;
}

}  // namespace chatterino
