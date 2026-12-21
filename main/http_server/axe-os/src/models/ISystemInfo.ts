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

interface IFinalTestPowerStatus {
    status: number;
    status_vout: number;
    status_iout: number;
    status_input: number;
    status_temperature: number;
    status_cml: number;
    status_other: number;
    status_mfr_specific: number;
}

interface ISelfTestParams {
    time: number;
    freq: number;
    vol: number;
    power_min: number;
    power_max: number;
    ghs_min: number;
    ghs_max: number;
    errorPercentage_min: number;
    errorPercentage_max: number;
    errorPercentage_delay: number;
    error_percentage_target_err_count: number;
    error_percentage_hashrate_min: number;
    power_target_err_count: number;
    fan_rpm_min: number;
    fan_rpm_max: number;
    fan_target_err_count: number;
    pool_detect_timeout: number;
    wifi_disconnect_timeout: number;
    target_temp: number;
    temp_target_err_count: number;
    temp_history_enabled: boolean;
    temp_history_interval_s: number;
    asicFrequency: number;
    asicVoltage: number;
    is_auto_clear: number;
    error_code: number;
    error_msg: string;
    is_finished: number;
    is_success: number;
    is_confirm: number;
    last_ghs: number;
    last_power: number;
    aging_elapsed: number;
    voltageTuningEnabled: boolean;
    vtTargetTemp?: number;
    vtSearchDirection?: 'down' | 'up';
    vtMinVoltageMv?: number;
    vtMaxVoltageMv?: number;
    pid_autofanspeed: boolean;
    pid_temptarget: number;
    pid_manualFanSpeed: number;
    fan_mode: 'auto' | 'manual';
    power_status: IFinalTestPowerStatus;
}

interface IFinalTest2Params {
    start_mode: 'AUTO' | 'MANUAL';
    time: number;
    freq: number;
    vol: number;
    power_min: number;
    power_max: number;
    ghs_min: number;
    ghs_max: number;
    errorPercentage_min: number;
    errorPercentage_max: number;
    errorPercentage_delay: number;
    error_percentage_target_err_count: number;
    error_percentage_hashrate_min: number;
    power_target_err_count: number;
    fan_rpm_min: number;
    fan_rpm_max: number;
    fan_target_err_count: number;
    target_temp: number;
    temp_target_err_count: number;
    temp_history_enabled: boolean;
    temp_history_interval_s: number;
    retry_on_failure: boolean;
    voltageTuningEnabled: boolean;
    vtTargetTemp?: number;
    vtSearchDirection?: 'down' | 'up';
    vtMinVoltageMv?: number;
    vtMaxVoltageMv?: number;
    pid_autofanspeed: boolean;
    pid_temptarget: number;
    pid_manualFanSpeed: number;
    fan_mode: 'auto' | 'manual';
    is_finished: number;
    is_success: number;
    error_code: number;
    error_msg: string;
    last_power: number;
    last_ghs: number;
    aging_elapsed: number;
}

export interface IRuntimeErrorCode {
    reason: string;
    [code: string]: string;
}

export interface ISystemInfo {
    vtStage?: 0 | 1 | 2 | 3;
    voltageTuningEnabled?: boolean;
    voltageTuningForcesAutoFan?: boolean;
    vtTargetTemp?: number;
    vtSearchDirection?: 'down' | 'up';
    vtMinVoltageMv?: number;
    vtMaxVoltageMv?: number;
    selfTestActive: number;
    selfTestParams: ISelfTestParams;
    finalTest2Params: IFinalTest2Params;
    display: string;
    rotation: number;
    invertscreen: number;
    displayTimeout: number;
    power: number,
    voltage: number,
    current: number,
    temp: number,
    temp2: number,
    ambi_temp: number | null,
    startup_status?: 'none' | 'cooling' | 'voltage_screening' | 'starting',
    startup_frequency_mhz?: number | null,
    startup_voltage_mv?: number | null,
    startup_asic_temp_c?: number | null,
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
    webVersion: string,
    axeOSVersion: string, // Legacy alias; identical to webVersion.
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
