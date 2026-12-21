import { HttpClient, HttpParams, HttpEvent } from '@angular/common/http';
import { Injectable } from '@angular/core';
import { delay, Observable, of, timeout } from 'rxjs';
import { eChartLabel } from 'src/models/enum/eChartLabel';
import { chartLabelKey } from 'src/models/enum/eChartLabel';
import { chartLabelValue } from 'src/models/enum/eChartLabel';
import { ISystemInfo } from 'src/models/ISystemInfo';
import { ISystemStatistics } from 'src/models/ISystemStatistics';
import { ISystemASIC } from 'src/models/ISystemASIC';
import { INetworkDiagnostics } from 'src/models/INetworkDiagnostics';

import { environment } from '../../environments/environment';

export interface ISystemBindingStatus {
  apEnabled: number;
  bindUser: boolean;
}

export interface IVoltageTuningPoint {
  frequency_mhz: number;
  voltage_mv: number;
  ceiling_mv: number;
  floor_mv?: number;
  baseline_ghs: number;
}
export interface IVoltageTuningMemory {
  capacity: number;
  points: IVoltageTuningPoint[];
}

@Injectable({
  providedIn: 'root'
})
export class SystemService {

  constructor(
    private httpClient: HttpClient
  ) { }

  public getVoltageTuningMemory(uri = ''): Observable<IVoltageTuningMemory> {
    return this.httpClient.get<IVoltageTuningMemory>(`${uri}/api/system/voltage-tuning`).pipe(timeout(15000));
  }

  public updateVoltageTuningMemory(uri: string, action: 'delete' | 'clear', frequency?: number): Observable<{ success: boolean }> {
    const body = action === 'clear' ? { action } : { action, frequency_mhz: frequency };
    return this.httpClient.post<{ success: boolean }>(`${uri}/api/system/voltage-tuning`, body).pipe(timeout(15000));
  }

  public getInfo(uri: string = ''): Observable<ISystemInfo> {
    if (environment.production) {
      return this.httpClient.get<ISystemInfo>(`${uri}/api/system/info`).pipe(timeout(5000));
    }

    // Mock data for development
    return of(
      {
        voltageTuningEnabled: true,
        voltageTuningForcesAutoFan: true,
        selfTestActive: 0,
        selfTestParams: {
          time: 600,
          freq: 525,
          vol: 1150,
          power_min: 10,
          power_max: 30,
          ghs_min: 900,
          ghs_max: 9999,
          errorPercentage_min: 0,
          errorPercentage_max: 100,
          errorPercentage_delay: 120,
          error_percentage_target_err_count: 15,
          error_percentage_hashrate_min: 900,
          power_target_err_count: 15,
          fan_rpm_min: 0,
          fan_rpm_max: 65535,
          fan_target_err_count: 15,
          pool_detect_timeout: 60,
          wifi_disconnect_timeout: 60,
          target_temp: 60,
          temp_target_err_count: 5,
          temp_history_enabled: false,
          temp_history_interval_s: 5,
          asicFrequency: 525,
          asicVoltage: 1150,
          is_auto_clear: 1,
          error_code: 0,
          error_msg: "null",
          is_finished: 0,
          is_success: 0,
          is_confirm: 0,
          last_ghs: 0,
          last_power: 0,
          aging_elapsed: 0,
          voltageTuningEnabled: true,
          pid_autofanspeed: true,
          pid_temptarget: 60,
          pid_manualFanSpeed: 100,
          fan_mode: "auto" as const,
          power_status: {
            status: 0,
            status_vout: 0,
            status_iout: 0,
            status_input: 0,
            status_temperature: 0,
            status_cml: 0,
            status_other: 0,
            status_mfr_specific: 0
          }
        },
        finalTest2Params: {
          start_mode: "MANUAL" as const,
          time: 1800,
          freq: 600,
          vol: 1150,
          power_min: 10,
          power_max: 30,
          ghs_min: 900,
          ghs_max: 1800,
          errorPercentage_min: 0,
          errorPercentage_max: 100,
          errorPercentage_delay: 120,
          error_percentage_target_err_count: 15,
          error_percentage_hashrate_min: 900,
          power_target_err_count: 20,
          fan_rpm_min: 0,
          fan_rpm_max: 65535,
          fan_target_err_count: 15,
          target_temp: 60,
          temp_target_err_count: 5,
          temp_history_enabled: false,
          temp_history_interval_s: 5,
          retry_on_failure: true,
          voltageTuningEnabled: true,
          pid_autofanspeed: true,
          pid_temptarget: 60,
          pid_manualFanSpeed: 100,
          fan_mode: "auto" as const,
          is_finished: 0,
          is_success: 0,
          error_code: 0,
          error_msg: "",
          last_power: 0,
          last_ghs: 0,
          aging_elapsed: 0
        },
        power: 11.670000076293945,
        voltage: 5208.75,
        current: 2237.5,
        temp: 60,
        temp2: 60,
        ambi_temp: 25,
        startup_status: 'none' as const,
        startup_frequency_mhz: null,
        startup_voltage_mv: null,
        vrTemp: 45,
        maxPower: 25,
        nominalVoltage: 5,
        hashRate: 475,
        hashRate_1m: 476,
        hashRate_10m: 477,
        hashRate_1h: 478,
        expectedHashrate: 420,
        errorPercentage: 0.2,
        errorPercentageAvg: 0.2,
        errorPercentage1m: 0.2,
        errorPercentage10m: 0.2,
        bestDiff: 238214491,
        bestSessionDiff: 21212121,
        freeHeap: 200504,
        freeHeapInternal: 200504,
        freeHeapSpiram: 200504,
        coreVoltage: 1200,
        coreVoltageActual: 1200,
        hostname: "Bitaxe",
        macAddr: "2C:54:91:88:C9:E3",
        ssid: "default",
        ipv4: "192.168.1.1",
        ipv6: "fe80::62be:b4ff:fe04:ea9c",
        wifiPass: "password",
        wifiStatus: "Connected!",
        wifiRSSI: -32,
        apEnabled: 0,
        sharesAccepted: 1,
        sharesRejected: 10,
        'error-code': [],
        sharesRejectedReasons: [
          { message: "Above target", count: 8 },
          { message: "Duplicate share", count: 2 }
        ],
        uptimeSeconds: 38,
        smallCoreCount: 672,
        ASICModel: "BM1370",
        stratumURL: "public-pool.io",
        stratumPort: 21496,
        stratumUser: "bc1q99n3pu025yyu0jlywpmwzalyhm36tg5u37w20d.bitaxe-U1",
        stratumSuggestedDifficulty: 1000,
        stratumExtranonceSubscribe: 0,
        stratumTLS: 0,
        stratumCert: "",
        fallbackStratumURL: "test.public-pool.io",
        fallbackStratumPort: 21497,
        fallbackStratumUser: "bc1q99n3pu025yyu0jlywpmwzalyhm36tg5u37w20d.bitaxe-U1",
        fallbackStratumSuggestedDifficulty: 1000,
        fallbackStratumExtranonceSubscribe: 0,
        fallbackStratumTLS: 0,
        fallbackStratumCert: "",
        poolDifficulty: 1000,
        responseTime: 10,
        isUsingFallbackStratum: 0,
        poolConnectionInfo: "IPv4 (TLS)",
        frequency: 485,
        version: "v2.12.0",
        webVersion: "v2.12.0",
        axeOSVersion: "v2.12.0",
        idfVersion: "v5.5.1",
        resetReason: "Power-on reset",
        boardVersion: "602",
        bindUser: false,
        display: "SSD1306 (128x32)",
        rotation: 0,
        invertscreen: 0,
        displayTimeout: -1,
        autofanspeed: 1,
        minFanSpeed: 25,
        fanspeed: 50,
        manualFanSpeed: 70,
        temptarget: 60,
        vtStage: 3 as const,
        statsFrequency: 30,
        fanrpm: 3583,
        fan2rpm: 4146,

        boardtemp1: 30,
        boardtemp2: 40,
        overheat_mode: 0,

        blockHeight: 811111,
        scriptsig: "..%..h..,H...ckpool.eu/solo.ckpool.org/",
        networkDifficulty: 155970000000000,
        hashrateMonitor: {
          asics: [{
            total: 441.2579,
            domains: [114.9901, 98.6658, 103.8136, 122.7133],
            errorCount: 4,
          }],
          hashrate: 441.2579,
        },
        blockFound: 0,
      }
    ).pipe(delay(1000));
  }

  public getBindingStatus(uri: string = ''): Observable<ISystemBindingStatus> {
    if (environment.production) {
      return this.httpClient.get<ISystemBindingStatus>(`${uri}/api/system/binding`).pipe(timeout(2000));
    }

    return of({ apEnabled: 0, bindUser: false }).pipe(delay(300));
  }

  public getStatistics(y1: string, y2: string, uri: string = ''): Observable<ISystemStatistics> {
    let columnList = [chartLabelKey(eChartLabel.hashrate), chartLabelKey(eChartLabel.power)];

    if ((y1 != chartLabelKey(eChartLabel.hashrate)) && (y1 != chartLabelKey(eChartLabel.power))) {
      columnList.push(y1);
    }
    if ((y2 != chartLabelKey(eChartLabel.hashrate)) && (y2 != chartLabelKey(eChartLabel.power))) {
      columnList.push(y2);
    }

    if (environment.production) {
      const options = { params: new HttpParams().set('columns', columnList.join(',')) };
      return this.httpClient.get<ISystemStatistics>(`${uri}/api/system/statistics`, options).pipe(timeout(5000));
    }

    // Mock data for development
    const hashrateData = [0,413.4903744405481,410.7764830376959,440.100549473198,430.5816012914026,452.5464981767163,414.9564271189586,498.7294609150379,411.1671601439723,491.327834852684];
    const powerData = [14.45068359375,14.86083984375,15.03173828125,15.1171875,15.1171875,15.1513671875,15.185546875,15.27099609375,15.30517578125,15.33935546875];
    const asicTempData = [-1,58.5,59.625,60.125,60.75,61.5,61.875,62.125,62.5,63];
    const vrTempData = [45,45,45,44,45,44,44,45,45,45];
    const asicVoltageData = [1221,1223,1219,1223,1217,1222,1221,1219,1221,1221];
    const voltageData = [5196.875,5204.6875,5196.875,5196.875,5196.875,5196.875,5196.875,5196.875,5196.875,5204.6875];
    const currentData = [2284.375,2284.375,2253.125,2284.375,2253.125,2231.25,2284.375,2253.125,2253.125,2284.375];
    const fanSpeedData = [48,52,50,52,53,54,50,50,48,48];
    const fanRpmData = [4032,3545,3904,3691,3564,3554,3691,3573,3701,4044];
    const fan2RpmData = [3545,3904,3691,3564,3554,3691,3573,3701,4044, 4032];
    const wifiRssiData = [-35,-34,-33,-34,-34,-34,-33,-35,-33,-34];
    const freeHeapData = [214504,212504,213504,210504,207504,209504,203504,202504,201504,200504];
    const responseTimeData = [15.1,14.5,14.3,15.1,13.1,16.1,28.6,18.4,17.7,17.6,18.0,15.5];
    const timestampData = [13131,18126,23125,28125,33125,38125,43125,48125,53125,58125];

    columnList.push("timestamp");
    let statisticsList: number[][] = [];

    for(let i: number = 0; i < 10; i++) {
      statisticsList[i] = [];
      for(let j: number = 0; j < columnList.length; j++) {
        switch (chartLabelValue(columnList[j])) {
          case eChartLabel.hashrate:     statisticsList[i][j] = hashrateData[i];     break;
          case eChartLabel.hashrate_1m:  statisticsList[i][j] = hashrateData[i];     break;
          case eChartLabel.hashrate_10m: statisticsList[i][j] = hashrateData[i];     break;
          case eChartLabel.hashrate_1h:  statisticsList[i][j] = hashrateData[i];     break;
          case eChartLabel.power:        statisticsList[i][j] = powerData[i];        break;
          case eChartLabel.asicTemp:     statisticsList[i][j] = asicTempData[i];     break;
          case eChartLabel.vrTemp:       statisticsList[i][j] = vrTempData[i];       break;
          case eChartLabel.asicVoltage:  statisticsList[i][j] = asicVoltageData[i];  break;
          case eChartLabel.voltage:      statisticsList[i][j] = voltageData[i];      break;
          case eChartLabel.current:      statisticsList[i][j] = currentData[i];      break;
          case eChartLabel.fanSpeed:     statisticsList[i][j] = fanSpeedData[i];     break;
          case eChartLabel.fanRpm:       statisticsList[i][j] = fanRpmData[i];       break;
          case eChartLabel.fan2Rpm:      statisticsList[i][j] = fan2RpmData[i];      break;
          case eChartLabel.wifiRssi:     statisticsList[i][j] = wifiRssiData[i];     break;
          case eChartLabel.freeHeap:     statisticsList[i][j] = freeHeapData[i];     break;
          case eChartLabel.responseTime: statisticsList[i][j] = responseTimeData[i]; break;
          default:
            if (columnList[j] === "timestamp") {
              statisticsList[i][j] = timestampData[i];
            } else {
              statisticsList[i][j] = 0;
            }
            break;
        }
      }
    }

    return of({
      currentTimestamp: 61125,
      labels: columnList,
      statistics: statisticsList
    });
  }

  public getNetworkDiagnostics(uri: string = ''): Observable<INetworkDiagnostics> {
    if (environment.production) {
      return this.httpClient.get<INetworkDiagnostics>(`${uri}/api/system/network-diagnostics`).pipe(timeout(5000));
    }

    return of({
      server: {
        status: 1,
        loginValid: true,
        requestInflight: false,
        lastOperation: 'update',
        lastLoginMs: 26000,
        lastUpdateMs: 42570,
        nextUpdateMs: 642570,
        lastHttpCode: 200,
        lastErr: 0,
        lastElapsedMs: 15737,
        consecutiveFailures: 0,
      },
      service: {
        status: 1,
        health: 2,
        clientId: 'AABBCCDDEEFF',
        keepaliveS: 60,
        reconnectMs: 5000,
        pubTopicNum: 2,
        subTopicNum: 1,
        lastRxMs: 51056,
        lastDisconnectErrno: 0,
        lastErrorType: 0,
        duplicateCmdCount: 0,
      },
      dns: {
        lastTarget: '114.114.114.114',
        lastProbeMs: 38003,
        lastOkMs: 38003,
        firstFailMs: 0,
        okCount: 2,
        failCount: 0,
      },
    }).pipe(delay(1000));
  }

  public restart(uri: string = '') {
    return this.httpClient.post(`${uri}/api/system/restart`, {}, {responseType: 'text'});
  }

  public identify(uri: string = '') {
    return this.httpClient.post(`${uri}/api/system/identify`, {}, {responseType: 'text'});
  }

  public updateSystem(uri: string = '', update: any) {
    if (environment.production) {
      return this.httpClient.patch(`${uri}/api/system`, update);
    } else {
      return of(true);
    }
  }

  private otaUpdate(file: File | Blob, url: string) {
    return new Observable<HttpEvent<string>>((subscriber) => {
      const reader = new FileReader();

      reader.onload = (event: any) => {
        const fileContent = event.target.result;

        return this.httpClient.post(url, fileContent, {
          reportProgress: true,
          observe: 'events',
          responseType: 'text', // Specify the response type
          headers: {
            'Content-Type': 'application/octet-stream', // Set the content type
          },
        }).subscribe({
          next: (event) => {
            subscriber.next(event);
          },
          error: (err) => {
            subscriber.error(err)
          },
          complete: () => {
            subscriber.complete();
          }
        });
      };
      reader.readAsArrayBuffer(file);
    });
  }

  public performOTAUpdate(file: File | Blob) {
    return this.otaUpdate(file, `/api/system/OTA`);
  }
  public performWWWOTAUpdate(file: File | Blob) {
    return this.otaUpdate(file, `/api/system/OTAWWW`);
  }

  public getAsicSettings(uri: string = ''): Observable<ISystemASIC> {
    if (environment.production) {
      return this.httpClient.get<ISystemASIC>(`${uri}/api/system/asic`).pipe(timeout(5000));
    }

    // Mock data for development
    return of({
      ASICModel: "BM1370",
      deviceModel: "Gamma",
      swarmColor: "purple",
      asicCount: 1,
      defaultFrequency: 485,
      frequencyOptions: [400, 425, 450, 475, 485, 500, 525, 550, 575],
      defaultVoltage: 1200,
      voltageOptions: [1100, 1150, 1200, 1250, 1300]
    }).pipe(delay(1000));
  }

  public getSwarmInfo(uri: string = ''): Observable<{ ip: string }[]> {
    return this.httpClient.get<{ ip: string }[]>(`${uri}/api/swarm/info`).pipe(timeout(5000));
  }

  public updateSwarm(uri: string = '', swarmConfig: any) {
    return this.httpClient.patch(`${uri}/api/swarm`, swarmConfig);
  }
}
