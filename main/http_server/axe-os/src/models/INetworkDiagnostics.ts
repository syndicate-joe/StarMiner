export interface IServerDiagnostics {
  status: number;
  loginValid: boolean;
  requestInflight: boolean;
  lastOperation: string;
  lastLoginMs: number;
  lastUpdateMs: number;
  nextUpdateMs: number;
  lastHttpCode: number;
  lastErr: number;
  lastElapsedMs: number;
  consecutiveFailures: number;
}

export interface IServiceDiagnostics {
  status: number;
  health: number;
  clientId: string;
  keepaliveS: number;
  reconnectMs: number;
  pubTopicNum: number;
  subTopicNum: number;
  lastRxMs: number;
  lastDisconnectErrno: number;
  lastErrorType: number;
  duplicateCmdCount: number;
}

export interface IDnsDiagnostics {
  lastTarget: string;
  lastProbeMs: number;
  lastOkMs: number;
  firstFailMs: number;
  okCount: number;
  failCount: number;
}

export interface INetworkDiagnostics {
  server: IServerDiagnostics;
  service: IServiceDiagnostics;
  dns: IDnsDiagnostics;
}
