// SPDX-License-Identifier: GPL-3.0-or-later

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
*
* Copyright (C) 2013 - 2024, nymea GmbH
* Copyright (C) 2024 - 2025, chargebyte austria GmbH
*
* This file is part of nymea-plugins.
*
* nymea-plugins is free software: you can redistribute it and/or modify
* it under the terms of the GNU General Public License as published by
* the Free Software Foundation, either version 3 of the License, or
* (at your option) any later version.
*
* nymea-plugins is distributed in the hope that it will be useful,
* but WITHOUT ANY WARRANTY; without even the implied warranty of
* MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
* General Public License for more details.
*
* You should have received a copy of the GNU General Public License
* along with nymea-plugins. If not, see <https://www.gnu.org/licenses/>.
*
* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#include "everestevse.h"
#include "extern-plugininfo.h"

EverestEvse::EverestEvse(EverestJsonRpcClient *client, Thing *thing, QObject *parent)
    : QObject{parent},
    m_client{client},
    m_thing{thing}
{
    m_index = thing->paramValue("index").toInt();

    connect(m_client, &EverestJsonRpcClient::availableChanged, this, [this](bool available){
        if (available) {
            qCDebug(dcEverest()) << "Evse: The connection is now available";
            initialize();
        } else {
            qCDebug(dcEverest()) << "Evse: The connection is not available any more.";
            m_initialized = false;
            m_statusKnown = false;
            m_thing->setStateValue("connected", false);
        }
    });

    connect(m_client, &EverestJsonRpcClient::evseStatusChanged, this, [this](int evseIndex, const EverestJsonRpcClient::EVSEStatus &evseStatus){
        // We are only insterested in our own status
        if (m_index != evseIndex || !m_initialized)
            return;

        m_evseStatus = evseStatus;
        processEvseStatus();
    });

    connect(m_client, &EverestJsonRpcClient::hardwareCapabilitiesChanged, this, [this](int evseIndex, const EverestJsonRpcClient::HardwareCapabilities &hardwareCapabilities){
        // We are only insterested in our own status
        if (m_index != evseIndex || !m_initialized)
            return;

        m_hardwareCapabilities = hardwareCapabilities;
        processHardwareCapabilities();
    });

    connect(m_client, &EverestJsonRpcClient::meterDataChanged, this, [this](int evseIndex, const EverestJsonRpcClient::MeterData &meterData){
        // We are only insterested in our own status
        if (m_index != evseIndex || !m_initialized)
            return;

        m_meterData = meterData;
        processMeterData();
    });

    if (m_client->available()) {
        qCDebug(dcEverest()) << "Evse: The connection is already available. Initializing the instance...";
        initialize();
    }
}

bool EverestEvse::statusKnown() const
{
    return m_statusKnown;
}

bool EverestEvse::pluggedIn() const
{
    return m_pluggedIn;
}

int EverestEvse::index() const
{
    return m_index;
}

EverestJsonRpcReply *EverestEvse::setChargingAllowed(bool allowed)
{
    return m_client->evseSetChargingAllowed(m_index, allowed);
}

EverestJsonRpcReply *EverestEvse::setACChargingCurrent(double current)
{
    return m_client->evseSetACChargingCurrent(m_index, current);
}

EverestJsonRpcReply *EverestEvse::setACChargingPhaseCount(int phaseCount)
{
    return m_client->evseSetACChargingPhaseCount(m_index, phaseCount);
}

EverestJsonRpcReply *EverestEvse::setDCChargingPower(double chargingPower)
{
    return m_client->evseSetDCChargingPower(m_index, chargingPower);
}

void EverestEvse::initialize()
{
    qCDebug(dcEverest()) << "Evse: Starting to initialize the data for" << m_thing->name();

    // Fetch all initial data for this device, once done we get notifications on data changes

    EverestJsonRpcReply *reply = m_client->evseGetInfo(m_index);
    connect(reply, &EverestJsonRpcReply::finished, reply, &EverestJsonRpcReply::deleteLater);
    connect(reply, &EverestJsonRpcReply::finished, this, [this, reply](){
        qCDebug(dcEverest()) << "Evse: Reply finished" << m_client->serverUrl().toString() << reply->method();
        if (reply->error()) {
            qCWarning(dcEverest()) << "Evse: JsonRpc reply finished with error" << reply->method() << reply->method() << reply->error();
            m_client->disconnectFromServer();
            return;
        }
        QVariantMap result = reply->response().value("result").toMap();
        EverestJsonRpcClient::ResponseError error = EverestJsonRpcClient::parseResponseError(result.value("error").toString());
        if (error) {
            qCWarning(dcEverest()) << "Evse: Reply finished with an error" << reply->method() << error;
            m_client->disconnectFromServer();
            return;
        }

        // Store data, thy will be processed once all replies arrived
        m_evseInfo = EverestJsonRpcClient::parseEvseInfo(result.value("info").toMap());


        EverestJsonRpcReply *reply = m_client->evseGetHardwareCapabilities(m_index);
        connect(reply, &EverestJsonRpcReply::finished, reply, &EverestJsonRpcReply::deleteLater);
        connect(reply, &EverestJsonRpcReply::finished, this, [this, reply](){
            qCDebug(dcEverest()) << "Evse: Reply finished" << m_client->serverUrl().toString() << reply->method();
            if (reply->error()) {
                qCWarning(dcEverest()) << "Evse: JsonRpc reply finished with error" << reply->method() << reply->method() << reply->error();
                m_client->disconnectFromServer();
                return;
            }
            QVariantMap result = reply->response().value("result").toMap();
            EverestJsonRpcClient::ResponseError error = EverestJsonRpcClient::parseResponseError(result.value("error").toString());
            if (error) {
                qCWarning(dcEverest()) << "Evse: Reply finished with an error" << reply->method() << error;
                m_client->disconnectFromServer();
                return;
            }

            // Store data, thy will be processed once all replies arrived
            m_hardwareCapabilities = EverestJsonRpcClient::parseHardwareCapabilities(result.value("hardware_capabilities").toMap());


            EverestJsonRpcReply *reply = m_client->evseGetStatus(m_index);
            connect(reply, &EverestJsonRpcReply::finished, reply, &EverestJsonRpcReply::deleteLater);
            connect(reply, &EverestJsonRpcReply::finished, this, [this, reply](){
                qCDebug(dcEverest()) << "Evse: Reply finished" << m_client->serverUrl().toString() << reply->method();
                if (reply->error()) {
                    qCWarning(dcEverest()) << "Evse: JsonRpc reply finished with error" << reply->method() << reply->method() << reply->error();
                    m_client->disconnectFromServer();
                    return;
                }

                QVariantMap result = reply->response().value("result").toMap();
                EverestJsonRpcClient::ResponseError error = EverestJsonRpcClient::parseResponseError(result.value("error").toString());
                if (error) {
                    qCWarning(dcEverest()) << "Evse: Reply finished with an error" << reply->method() << error;
                    m_client->disconnectFromServer();
                    return;
                }

                // Store data, thy will be processed once all replies arrived
                m_evseStatus = EverestJsonRpcClient::parseEvseStatus(result.value("status").toMap());


                EverestJsonRpcReply *reply = m_client->evseGetMeterData(m_index);
                connect(reply, &EverestJsonRpcReply::finished, reply, &EverestJsonRpcReply::deleteLater);
                connect(reply, &EverestJsonRpcReply::finished, this, [this, reply](){
                    qCDebug(dcEverest()) << "Evse: Reply finished" << m_client->serverUrl().toString() << reply->method();
                    if (reply->error()) {
                        qCWarning(dcEverest()) << "Evse: JsonRpc reply finished with error" << reply->method() << reply->method() << reply->error();
                        // FIXME: check what we do if an init call failes. Do we stay disconnected and show an error or do we ignore it...
                    }
                    QVariantMap result = reply->response().value("result").toMap();
                    EverestJsonRpcClient::ResponseError error = EverestJsonRpcClient::parseResponseError(result.value("error").toString());
                    if (error) {
                        if (error == EverestJsonRpcClient::ResponseErrorErrorNoDataAvailable) {
                            qCDebug(dcEverest()) << "Evse: There are no meter data available. Either there is no meter or the meter data are not available yet on EVSE side.";
                        } else {
                            // FIXME: check what we do if an init call failes. Do we stay disconnected and show an error or do we ignore it...
                            qCWarning(dcEverest()) << "Evse: Reply finished with an error" << reply->method() << error;
                        }
                    }
                    // Store data, thy will be processed once all replies arrived
                    m_meterData = EverestJsonRpcClient::parseMeterData(result.value("meter_data").toMap());

                    qCDebug(dcEverest()) << "Evse: The initialization of" << m_thing->name() << "has finished, the charger is now connected.";
                    m_initialized = true;

                    // Set all initial states
                    m_thing->setStateValue("connected", true);

                    // Process all data after beeing connected
                    processEvseStatus();
                    processHardwareCapabilities();
                    processMeterData();

                });
            });
        });
    });
}

void EverestEvse::processEvseStatus()
{
    const bool pluggedIn = m_evseStatus.evseState != EverestJsonRpcClient::EvseStateUnplugged;
    const bool plugChanged = m_statusKnown && pluggedIn != m_pluggedIn;
    m_statusKnown = true;
    m_pluggedIn = pluggedIn;
    if ((m_thing->thingClassId() == everestChargerAcThingClassId || m_thing->thingClassId() == everestChargerAcRfidThingClassId || m_thing->thingClassId() == everestChargerPceThingClassId)) {
        m_thing->setStateValue(QStringLiteral("power"), m_evseStatus.chargingAllowed);
        m_thing->setStateValue(QStringLiteral("sessionEnergy"), m_evseStatus.chargedEnergyWh / 1000.0);
        m_thing->setStateValue(QStringLiteral("state"), m_evseStatus.evseStateString);
        m_thing->setStateValue(QStringLiteral("charging"), m_evseStatus.evseState == EverestJsonRpcClient::EvseStateCharging);
        m_thing->setStateValue(QStringLiteral("pluggedIn"), m_evseStatus.evseState != EverestJsonRpcClient::EvseStateUnplugged);

        m_thing->setStateValue(QStringLiteral("phaseCount"), m_evseStatus.acChargeStatus.activePhaseCount);
        m_thing->setStateValue(QStringLiteral("desiredPhaseCount"), m_evseStatus.acChargeStatus.activePhaseCount);

        if (m_evseStatus.acChargeParameters.maxCurrent > 0)
            m_thing->setStateValue(QStringLiteral("maxChargingCurrent"), m_evseStatus.acChargeParameters.maxCurrent);

    } else if (m_thing->thingClassId() == everestChargerDcThingClassId) {

        m_thing->setStateValue(everestChargerDcPowerStateTypeId, m_evseStatus.chargingAllowed);
        m_thing->setStateValue(everestChargerDcSessionEnergyStateTypeId, m_evseStatus.chargedEnergyWh / 1000.0);
        m_thing->setStateValue(everestChargerDcStateStateTypeId, m_evseStatus.evseStateString);
        m_thing->setStateValue(everestChargerDcChargingStateTypeId, m_evseStatus.evseState == EverestJsonRpcClient::EvseStateCharging);
        m_thing->setStateValue(everestChargerDcPluggedInStateTypeId, m_evseStatus.evseState != EverestJsonRpcClient::EvseStateUnplugged);


        if (m_evseStatus.evseState == EverestJsonRpcClient::EvseStateCharging) {
            if (m_thing->stateValue(everestChargerDcCurrentPowerStateTypeId).toDouble() > 0) {
                m_thing->setStateValue(everestChargerDcChargingStateStateTypeId, "charging");
            } else {
                m_thing->setStateValue(everestChargerDcChargingStateStateTypeId, "discharging");
            }
        } else {
            m_thing->setStateValue(everestChargerDcChargingStateStateTypeId, "idle");
        }

    }
    if (plugChanged)
        emit pluggedInChanged(pluggedIn);
}

void EverestEvse::processHardwareCapabilities()
{
    if ((m_thing->thingClassId() == everestChargerAcThingClassId || m_thing->thingClassId() == everestChargerAcRfidThingClassId || m_thing->thingClassId() == everestChargerPceThingClassId)) {
        if (!m_hardwareCapabilities.phaseSwitchDuringCharging) {
            // Only option left is set the desired phase count to 3, force that value
            m_thing->setStatePossibleValues(QStringLiteral("desiredPhaseCount"), { 3 });
            m_thing->setStateValue(QStringLiteral("desiredPhaseCount"), 3);
            m_thing->setStateValue(QStringLiteral("phaseCount"), 3);
        } else {
            m_thing->setStatePossibleValues(QStringLiteral("desiredPhaseCount"), { 1, 3 });
        }

        m_thing->setStateMaxValue(QStringLiteral("maxChargingCurrent"), m_hardwareCapabilities.maxCurrentImport);
        m_thing->setStateMinValue(QStringLiteral("maxChargingCurrent"), m_hardwareCapabilities.minCurrentImport == 0 ? 6 : m_hardwareCapabilities.minCurrentImport);
    }
}

void EverestEvse::processMeterData()
{
    if ((m_thing->thingClassId() == everestChargerAcThingClassId || m_thing->thingClassId() == everestChargerAcRfidThingClassId || m_thing->thingClassId() == everestChargerPceThingClassId)) {

        m_thing->setStateValue(QStringLiteral("currentPower"), m_meterData.powerTotal);

        m_thing->setStateValue(QStringLiteral("currentPowerPhaseA"), m_meterData.powerL1);
        m_thing->setStateValue(QStringLiteral("currentPowerPhaseB"), m_meterData.powerL2);
        m_thing->setStateValue(QStringLiteral("currentPowerPhaseC"), m_meterData.powerL3);

        m_thing->setStateValue(QStringLiteral("currentPhaseA"), m_meterData.currentL1);
        m_thing->setStateValue(QStringLiteral("currentPhaseB"), m_meterData.currentL2);
        m_thing->setStateValue(QStringLiteral("currentPhaseC"), m_meterData.currentL3);

        m_thing->setStateValue(QStringLiteral("voltagePhaseA"), m_meterData.voltageL1);
        m_thing->setStateValue(QStringLiteral("voltagePhaseB"), m_meterData.voltageL2);
        m_thing->setStateValue(QStringLiteral("voltagePhaseC"), m_meterData.voltageL3);

        m_thing->setStateValue(QStringLiteral("totalEnergyConsumed"), m_meterData.energyImportedTotal / 1000.0);
    } else if (m_thing->thingClassId() == everestChargerDcThingClassId) {

        m_thing->setStateValue(everestChargerDcCurrentPowerStateTypeId, m_meterData.powerTotal);

        m_thing->setStateValue(everestChargerDcCurrentPowerPhaseAStateTypeId, m_meterData.powerL1);
        m_thing->setStateValue(everestChargerDcCurrentPowerPhaseBStateTypeId, m_meterData.powerL2);
        m_thing->setStateValue(everestChargerDcCurrentPowerPhaseCStateTypeId, m_meterData.powerL3);

        m_thing->setStateValue(everestChargerDcCurrentPhaseAStateTypeId, m_meterData.currentL1);
        m_thing->setStateValue(everestChargerDcCurrentPhaseBStateTypeId, m_meterData.currentL2);
        m_thing->setStateValue(everestChargerDcCurrentPhaseCStateTypeId, m_meterData.currentL3);

        m_thing->setStateValue(everestChargerDcVoltagePhaseAStateTypeId, m_meterData.voltageL1);
        m_thing->setStateValue(everestChargerDcVoltagePhaseBStateTypeId, m_meterData.voltageL2);
        m_thing->setStateValue(everestChargerDcVoltagePhaseCStateTypeId, m_meterData.voltageL3);

        m_thing->setStateValue(everestChargerDcTotalEnergyConsumedStateTypeId, m_meterData.energyImportedTotal / 1000.0);
        m_thing->setStateValue(everestChargerDcTotalEnergyProducedStateTypeId, m_meterData.energyExportedTotal/ 1000.0);
    }
}
