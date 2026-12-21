interface ISharesRejectedStat {
    message: string;
    count: number;
}

interface IHashrateMonitorAsic {
    total: number;
    domains?: number[];
    errorCount: number;
}

interface IHashrateMonitor {
    asics: IHashrateMonitorAsic[];
}

export interface IRuntimeErrorCode {
    reason: string;
    [code: string]: string;
}

export interface ISystemInfo {
    display: string;
    rotation: number;
    invertscreen: number;
    displayTimeout: number;
    power: number,
    voltage: number,
    current: number,
    temp: number,
    temp2: number,
    vrTemp: number,
    maxPower: number,
    nominalVoltage: number,
    hashRate: number,
    hashRate_1m: number,
    hashRate_10m: number,
    hashRate_1h: number,
    expectedHashrate: number,
    errorPercentage: number,
    errorPercentageAvg: number,
    errorPercentage1m: number,
    errorPercentage10m: number,
    bestDiff: number,
    bestSessionDiff: number,
    freeHeap: number,
    freeHeapInternal: number,
    freeHeapSpiram: number,
    coreVoltage: number,
    hostname: string,
    macAddr: string,
    ssid: string,
    wifiStatus: string,
    ipv4: string,
    ipv6: string,
    wifiRSSI: number,
    apEnabled: number,
    sharesAccepted: number,
    sharesRejected: number,
    'error-code': IRuntimeErrorCode[],
    sharesRejectedReasons: ISharesRejectedStat[];
    uptimeSeconds: number,
    smallCoreCount: number,
    ASICModel: string,
    stratumURL: string,
    stratumPort: number,
    stratumUser: string,
    stratumSuggestedDifficulty: number,
    stratumExtranonceSubscribe: number,
    stratumTLS: number,
    stratumCert: string,
    stratumCoinType?: 'BTC' | 'OTHER',
    fallbackStratumCoinType?: 'BTC' | 'OTHER',
    fallbackStratumURL: string,
    fallbackStratumPort: number,
    fallbackStratumTLS: number,
    fallbackStratumCert: string,
    fallbackStratumUser: string,
    fallbackStratumSuggestedDifficulty: number,
    fallbackStratumExtranonceSubscribe: number,
    poolDifficulty: number,
    responseTime: number,
    isUsingFallbackStratum: number,
    poolConnectionInfo: string,
    frequency: number,
    version: string,
    axeOSVersion: string,
    idfVersion: string,
    resetReason: string,
    boardVersion: string,
    bindUser: boolean,
    autofanspeed: number,
    minFanSpeed: number,
    fanspeed: number,
    manualFanSpeed: number,
    temptarget: number,
    fanrpm: number,
    fan2rpm: number,
    statsFrequency: number,
    coreVoltageActual: number,

    boardtemp1?: number,
    boardtemp2?: number,
    overheat_mode: number,
    power_fault?: string,
    overclockEnabled?: number,

    blockHeight?: number,
    scriptsig?: string,
    networkDifficulty?: number,

    hashrateMonitor: IHashrateMonitor,
    blockFound: number,
}
