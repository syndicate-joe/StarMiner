import { HttpErrorResponse } from '@angular/common/http';
import { Component, Input, OnInit, OnDestroy, OnChanges, SimpleChanges } from '@angular/core';
import { AbstractControl, FormBuilder, FormGroup, FormControl, Validators } from '@angular/forms';
import { ToastrService } from 'ngx-toastr';
import { forkJoin, merge, startWith, Subject, takeUntil, pairwise, BehaviorSubject, Observable, finalize, switchMap, tap } from 'rxjs';
import { LoadingService } from 'src/app/services/loading.service';
import { SystemService, IVoltageTuningMemory, IVoltageTuningPoint } from 'src/app/services/system.service';
import { ActivatedRoute } from '@angular/router';

type Dropdown = {
  name: string;
  value: number;
}[]

const DISPLAY_TIMEOUT_STEPS = [0, 1, 2, 5, 15, 30, 60, 60 * 2, 60 * 4, 60* 8, -1];
const STATS_FREQUENCY_STEPS = [0, 30, 60, 60 * 2, 60 * 6, 60 * 14, 60 * 28, 60 * 60];

const FAN_SETTINGS = ['autofanspeed', 'temptarget', 'minfanspeed', 'manualFanSpeed'];

type TuningSettings = { frequency: number; vtMinVoltageMv?: number; vtMaxVoltageMv?: number };
type SettingsUpdate = TuningSettings & {
  voltageTuningEnabled?: boolean;
  vtSearchDirection?: string;
  vtTargetTemp?: number;
  stratumPassword?: string;
} & Record<string, unknown>;

@Component({
  selector: 'app-edit',
  templateUrl: './edit.component.html',
  styles: [`
    .voltage-points-list.p-button,
    .voltage-points-list.p-button:enabled:hover,
    .voltage-points-list.p-button:enabled:active {
      background: transparent;
      border: 1px solid var(--primary-color);
      color: var(--primary-color);
    }
    .voltage-points-list.p-button:enabled:hover { color: var(--text-color); }
    .voltage-points-action.p-button {
      justify-content: center;
      min-width: 5.25rem;
      min-height: 2.25rem;
      padding: 0.4375rem 0.875rem;
      font-size: 0.875rem;
      line-height: 1.25;
      white-space: nowrap;
    }
    .tuning-action-button.p-button,
    .tuning-action-button.p-button:enabled:focus,
    .tuning-action-button.p-button:enabled:hover,
    .tuning-action-button.p-button:enabled:active {
      color: #fff;
    }
  `]
})

export class EditComponent implements OnInit, OnDestroy, OnChanges {
  public readonly tuningTargetTempMin = 60;
  public readonly tuningTargetTempMax = 66;
  private formSubject = new BehaviorSubject<FormGroup | null>(null);
  public form$: Observable<FormGroup | null> = this.formSubject.asObservable();

  public form!: FormGroup;

  public firmwareUpdateProgress: number | null = null;
  public websiteUpdateProgress: number | null = null;

  public savedChanges: boolean = false;
  public settingsUnlocked: boolean = false;
  private liveMinimumFanSpeed = false;
  private voltageTuningForcesAutoFan = false;
  public voltagePointsVisible = false;
  public voltagePointsLoading = false;
  public voltagePointsBusy = false;
  public voltagePointsError = '';
  public voltagePointsCapacity = 32;
  public voltagePoints: IVoltageTuningPoint[] = [];
  public confirmClearVoltagePoints = false;
  public pendingTuningSave?: SettingsUpdate;
  private savedTuningSettings?: TuningSettings;
  private voltagePointsRequests$ = new Subject<void>();

  @Input() uri = '';

  // Store frequency and voltage options from API
  public defaultFrequency: number = 0;
  public frequencyOptions: number[] = [];
  public defaultVoltage: number = 0;
  public voltageOptions: number[] = [];
  public tuningVoltageMinMv = 1000;
  public tuningVoltageMaxMv = 65535;

  private destroy$ = new Subject<void>();

  public displays = ["NONE", "SSD1306 (128x32)", "SSD1309 (128x64)", "SH1107 (64x128)", "SH1107 (128x128)"];
  public rotations = [0, 90, 180, 270];
  public displayTimeoutControl: FormControl;
  public statsFrequencyControl: FormControl;

  constructor(
    private fb: FormBuilder,
    private systemService: SystemService,
    private toastr: ToastrService,
    private loadingService: LoadingService,
    private route: ActivatedRoute,
  ) {
    // Check URL parameter for settings unlock
    this.route.queryParams.subscribe(params => {
      const urlOcParam = params['oc'] !== undefined;
      if (urlOcParam) {
        // If ?oc is in URL, enable overclock and save to NVS
        this.settingsUnlocked = true;
        this.saveOverclockSetting(1);
        console.log(
          '🎉 The ancient seals have been broken!\n' +
          '⚡ Unlimited power flows through your miner...\n' +
          '🔧 You can now set custom frequency and voltage values.\n' +
          '⚠️ Remember: with great power comes great responsibility!'
        );
      } else {
        // If ?oc is not in URL, check NVS setting (will be loaded in ngOnInit)
        console.log('🔒 Here be dragons! Advanced settings are locked for your protection. \n' +
          'Only the bravest miners dare to venture forth... \n' +
          'If you wish to unlock dangerous overclocking powers, add: %c?oc',
          'color: #ff4400; text-decoration: underline; cursor: pointer; font-weight: bold;',
          'to the current URL'
        );
      }
    });

    this.displayTimeoutControl = new FormControl();
    this.displayTimeoutControl.valueChanges.pipe(pairwise()).subscribe(([prev, next]) => {
      if (prev === next) {
        return;
      }

      this.form.patchValue({ displayTimeout: DISPLAY_TIMEOUT_STEPS[next] });
      this.form.controls['displayTimeout'].markAsDirty();
    });

    this.statsFrequencyControl = new FormControl();
    this.statsFrequencyControl.valueChanges.pipe(pairwise()).subscribe(([prev, next]) => {
      if (prev === next) {
        return;
      }

      this.form.patchValue({ statsFrequency: STATS_FREQUENCY_STEPS[next] });
      this.form.controls['statsFrequency'].markAsDirty();
    });
  }

  private saveOverclockSetting(enabled: number) {
    const deviceUri = this.uri || '';
    this.systemService.updateSystem(deviceUri, { overclockEnabled: enabled })
      .subscribe({
        next: () => {
          console.log(`Overclock setting saved: ${enabled === 1 ? 'enabled' : 'disabled'}`);
        },
        error: (err) => {
          console.error(`Failed to save overclock setting: ${err.message}`);
        }
      });
  }

  ngOnInit(): void {
    this.loadDeviceSettings();
  }

  ngOnChanges(changes: SimpleChanges): void {
    // When URI changes, reload the device settings
    if (changes['uri'] && !changes['uri'].firstChange) {
      this.closeVoltagePoints();
      this.loadDeviceSettings();
    }
  }

  private loadDeviceSettings(): void {
    const deviceUri = this.uri || '';
    this.pendingTuningSave = undefined;
    this.savedTuningSettings = undefined;


    // Fetch both system info and ASIC settings in parallel
    forkJoin({
      info: this.systemService.getInfo(deviceUri),
      asic: this.systemService.getAsicSettings(deviceUri)
    })
    .pipe(
      this.loadingService.lockUIUntilComplete(),
      takeUntil(this.destroy$)
    )
    .subscribe(({ info, asic }) => {
      // Store the frequency and voltage options from the API
      this.defaultFrequency = asic.defaultFrequency;
      this.frequencyOptions = asic.frequencyOptions;
      this.defaultVoltage = asic.defaultVoltage;
      this.voltageOptions = asic.voltageOptions;
      this.tuningVoltageMinMv = asic.voltageTuningLimits?.minMv ?? 1000;
      this.tuningVoltageMaxMv = asic.voltageTuningLimits?.maxMv ?? 65535;
      this.liveMinimumFanSpeed = ['601a-5', '602a-5'].includes(info.boardVersion);

      // Check if overclock is enabled in NVS
      if (info.overclockEnabled === 1) {
        this.settingsUnlocked = true;
        console.log(
          '🎉 Overclock mode is enabled from NVS settings!\n' +
          '⚡ Custom frequency and voltage values are available.'
        );
      }

        this.form = this.fb.group({
          display: [info.display, [Validators.required]],
          rotation: [info.rotation, [Validators.required]],
          invertscreen: [info.invertscreen == 1],
          displayTimeout: [info.displayTimeout, [
            Validators.required,
            Validators.min(-1),
            Validators.max(this.displayTimeoutMaxValue)
          ]],
          coreVoltage: [info.coreVoltage, [Validators.required]],
          frequency: [info.frequency, [Validators.required]],
          autofanspeed: [info.autofanspeed == 1, [Validators.required]],
          minfanspeed: [info.minFanSpeed, [Validators.required, Validators.min(0), Validators.max(99)]],
          manualFanSpeed: [info.manualFanSpeed, [Validators.required]],
          temptarget: [info.temptarget, [Validators.required]],
          overheat_mode: [info.overheat_mode, [Validators.required]],
          statsFrequency: [info.statsFrequency, [
            Validators.required,
            Validators.min(0),
            Validators.max(this.statsFrequencyMaxValue)
          ]]
        });

        // Older firmware exposed the shared switch only inside aging results.
        const voltageTuningEnabled = info.voltageTuningEnabled
          ?? info.selfTestParams?.voltageTuningEnabled
          ?? info.finalTest2Params?.voltageTuningEnabled;
        const forcesAutoFan = info.voltageTuningForcesAutoFan === true;
        this.voltageTuningForcesAutoFan = forcesAutoFan;
        if (typeof voltageTuningEnabled === 'boolean') {
          this.form.addControl('voltageTuningEnabled', this.fb.control(voltageTuningEnabled));
          if (typeof info.vtTargetTemp === 'number') {
            this.form.addControl('vtTargetTemp', this.fb.control(info.vtTargetTemp, [
              Validators.required, Validators.min(this.tuningTargetTempMin), Validators.max(this.tuningTargetTempMax),
              control => Number.isInteger(control.value) ? null : { tuningTargetTemp: true }
            ]));
          }
        }
        if (typeof voltageTuningEnabled === 'boolean' &&
            (info.vtSearchDirection === 'down' || info.vtSearchDirection === 'up') &&
            typeof info.vtMinVoltageMv === 'number' && typeof info.vtMaxVoltageMv === 'number') {
          this.form.addControl('vtSearchDirection', this.fb.control(info.vtSearchDirection));
          const voltageValidators = [
            Validators.required, Validators.min(this.tuningVoltageMinMv), Validators.max(this.tuningVoltageMaxMv),
            (control: AbstractControl) => Number.isInteger(control.value) ? null : { voltageInteger: true }
          ];
          this.form.addControl('vtMinVoltageMv', this.fb.control(info.vtMinVoltageMv, voltageValidators));
          this.form.addControl('vtMaxVoltageMv', this.fb.control(info.vtMaxVoltageMv, voltageValidators));
          this.form.addValidators(group =>
            group.get('voltageTuningEnabled')?.value === true &&
            group.get('vtMinVoltageMv')!.value >= group.get('vtMaxVoltageMv')!.value
              ? { voltageTuningRange: true }
              : null
          );
          this.savedTuningSettings = {
            frequency: info.frequency, vtMinVoltageMv: info.vtMinVoltageMv, vtMaxVoltageMv: info.vtMaxVoltageMv,
          };
        }
        const tuningEnabled = this.form.get('voltageTuningEnabled');
        if (tuningEnabled) {
          const tuningControls = ['vtSearchDirection', 'vtMinVoltageMv', 'vtMaxVoltageMv', 'vtTargetTemp']
            .map(name => this.form.controls[name]).filter(Boolean);
          tuningEnabled.valueChanges.pipe(
            startWith(tuningEnabled.value),
            takeUntil(this.destroy$)
          ).subscribe(enabled => {
            for (const control of tuningControls) {
              if (enabled) {
                control.enable({emitEvent: false});
              } else {
                control.disable({emitEvent: false});
              }
            }
            if (!enabled) this.closeVoltagePoints();
          });
        }
        this.formSubject.next(this.form);

      const { autofanspeed, temptarget, minfanspeed, manualFanSpeed } = this.form.controls;
      const fanChanges = tuningEnabled ? merge(autofanspeed.valueChanges, tuningEnabled.valueChanges) : autofanspeed.valueChanges;
      fanChanges.pipe(
        startWith(null),
        takeUntil(this.destroy$)
      ).subscribe(() => {
        const forcedAuto = forcesAutoFan && tuningEnabled?.value === true;
        const options = { emitEvent: false };
        for (const control of [autofanspeed, minfanspeed]) {
          if (forcedAuto) control.disable(options);
          else control.enable(options);
        }
        if (forcedAuto || autofanspeed.value) manualFanSpeed.disable(options);
        else manualFanSpeed.enable(options);
        if (forcedAuto || !autofanspeed.value) temptarget.disable(options);
        else temptarget.enable(options);
      });

      // Add custom value to predefined steps
      if (DISPLAY_TIMEOUT_STEPS.filter(x => x === info.displayTimeout).length === 0) {
        DISPLAY_TIMEOUT_STEPS.push(info.displayTimeout);
        DISPLAY_TIMEOUT_STEPS.sort((a, b) => a - b);
        DISPLAY_TIMEOUT_STEPS.push(DISPLAY_TIMEOUT_STEPS.shift() as number);
      }

      this.displayTimeoutControl.setValue(
        DISPLAY_TIMEOUT_STEPS.findIndex(x => x === info.displayTimeout)
      );

      // Add custom value to predefined steps
      if (STATS_FREQUENCY_STEPS.filter(x => x === info.statsFrequency).length === 0) {
        STATS_FREQUENCY_STEPS.push(info.statsFrequency);
        STATS_FREQUENCY_STEPS.sort((a, b) => a - b);
      }

      this.statsFrequencyControl.setValue(
        STATS_FREQUENCY_STEPS.findIndex(x => x === info.statsFrequency)
      );
    });
  }

  ngOnDestroy(): void {
    this.closeVoltagePoints();
    this.voltagePointsRequests$.complete();
    this.destroy$.next();
    this.destroy$.complete();
  }

  public openVoltagePoints(event: Event): void {
    event.preventDefault();
    event.stopPropagation();
    this.voltagePointsVisible = true;
    this.voltagePoints = [];
    this.confirmClearVoltagePoints = false;
    this.refreshVoltagePoints();
  }

  public closeVoltagePoints(): void {
    this.voltagePointsRequests$.next();
    this.voltagePointsVisible = false;
    this.voltagePointsLoading = this.voltagePointsBusy = false;
    this.confirmClearVoltagePoints = false;
  }

  private applyVoltagePoints(memory: IVoltageTuningMemory): void {
    const fields: (keyof IVoltageTuningPoint)[] = ['frequency_mhz', 'voltage_mv', 'ceiling_mv', 'baseline_ghs'];
    if (!memory || !Number.isInteger(memory.capacity) || memory.capacity < 1 || !Array.isArray(memory.points) ||
        memory.points.length > memory.capacity || memory.points.some(point =>
          !point || fields.some(field => typeof point[field] !== 'number' || !Number.isFinite(point[field])))) {
      throw new Error('Unsupported voltage memory response');
    }
    this.voltagePoints = [...memory.points].sort((a, b) => a.frequency_mhz - b.frequency_mhz);
    this.voltagePointsCapacity = memory.capacity;
  }

  public refreshVoltagePoints(): void {
    if (this.voltagePointsBusy) return;
    this.voltagePointsRequests$.next();
    this.voltagePointsError = '';
    this.voltagePointsLoading = true;
    this.systemService.getVoltageTuningMemory(this.uri || '').pipe(
      tap(memory => this.applyVoltagePoints(memory)),
      takeUntil(this.voltagePointsRequests$), takeUntil(this.destroy$),
      finalize(() => this.voltagePointsLoading = false)
    ).subscribe({ error: (error: HttpErrorResponse) => {
      this.voltagePointsError = error.status === 404
        ? 'Saved voltage points are not supported by this firmware.'
        : 'Could not load saved voltage points. Please retry.';
    }});
  }

  public deleteVoltagePoint(point: IVoltageTuningPoint): void {
    this.changeVoltagePoints('delete', point.frequency_mhz);
  }

  public clearVoltagePoints(): void {
    if (!this.confirmClearVoltagePoints) return;
    this.changeVoltagePoints('clear');
  }

  private changeVoltagePoints(action: 'delete' | 'clear', frequency?: number): void {
    if (this.voltagePointsBusy || this.voltagePointsLoading) return;
    const uri = this.uri || '';
    this.voltagePointsError = '';
    this.voltagePointsBusy = true;
    let saved = false;
    this.systemService.updateVoltageTuningMemory(uri, action, frequency).pipe(
      tap(response => {
        if (response.success !== true) throw new Error('Memory update was not accepted');
        saved = true;
        this.confirmClearVoltagePoints = false;
      }),
      switchMap(() => this.systemService.getVoltageTuningMemory(uri)),
      tap(memory => this.applyVoltagePoints(memory)),
      takeUntil(this.voltagePointsRequests$), takeUntil(this.destroy$),
      finalize(() => this.voltagePointsBusy = false)
    ).subscribe({
      next: () => this.toastr.success(action === 'clear' ? 'Saved voltage points cleared' : 'Saved voltage point deleted'),
      error: () => {
        this.voltagePointsError = saved ? 'Change saved, but the list could not be refreshed. Please retry.'
          : 'Could not update saved voltage points. Please retry.';
        this.toastr.error(this.voltagePointsError);
      }
    });
  }

  public updateSystem() {
    if (this.pendingTuningSave) return;
    if (this.form.invalid) {
      this.form.markAllAsTouched();
      return;
    }
    const form: SettingsUpdate = this.form.getRawValue();

    if (form.stratumPassword === '*****') {
      delete form.stratumPassword;
    }
    if (form.voltageTuningEnabled === false) {
      delete form.vtSearchDirection;
      delete form.vtMinVoltageMv;
      delete form.vtMaxVoltageMv;
      delete form.vtTargetTemp;
    } else if (this.tuningControlsFan) {
      for (const field of FAN_SETTINGS) delete form[field];
    }

    const saved = this.savedTuningSettings;
    if (saved && (form.frequency !== saved.frequency ||
        (form.vtMinVoltageMv !== undefined && form.vtMinVoltageMv !== saved.vtMinVoltageMv) ||
        (form.vtMaxVoltageMv !== undefined && form.vtMaxVoltageMv !== saved.vtMaxVoltageMv))) {
      this.pendingTuningSave = form;
      return;
    }
    this.saveSystem(form);
  }

  public confirmTuningSave(): void {
    const update = this.pendingTuningSave;
    this.pendingTuningSave = undefined;
    if (update) this.saveSystem(update);
  }

  public cancelTuningSave(): void {
    this.pendingTuningSave = undefined;
  }

  private saveSystem(form: SettingsUpdate): void {
    const deviceUri = this.uri || '';
    this.systemService.updateSystem(deviceUri, form)
      .pipe(this.loadingService.lockUIUntilComplete())
      .subscribe({
        next: () => {
          const successMessage = this.uri ? `Saved settings for ${this.uri}` : 'Saved settings';
          if (this.isRestartRequired) {
            this.toastr.warning('You must restart this device after saving for changes to take effect.');
          }
          this.toastr.success(successMessage);
          if (this.savedTuningSettings && deviceUri === (this.uri || '')) {
            this.savedTuningSettings = {
              frequency: form.frequency,
              vtMinVoltageMv: form.vtMinVoltageMv ?? this.savedTuningSettings.vtMinVoltageMv,
              vtMaxVoltageMv: form.vtMaxVoltageMv ?? this.savedTuningSettings.vtMaxVoltageMv,
            };
          }
          this.savedChanges = true;
        },
        error: (err: HttpErrorResponse) => {
          const errorMessage = this.uri ? `Could not save settings for ${this.uri}. ${err.message}` : `Could not save settings. ${err.message}`;
          this.toastr.error(errorMessage);
          this.savedChanges = false;
        }
      });
  }

  disableOverheatMode() {
    this.form.patchValue({ overheat_mode: 0 });
    this.updateSystem();
  }

  toggleOverclockMode(enable: boolean) {
    this.settingsUnlocked = enable;
    this.saveOverclockSetting(enable ? 1 : 0);

    if (enable) {
      console.log(
        '🎉 Overclock mode enabled!\n' +
        '⚡ Custom frequency and voltage values are now available.'
      );
    } else {
      console.log('🔒 Overclock mode disabled. Using safe preset values only.');
    }
  }

  public restart() {
    this.systemService.restart(this.uri)
      .pipe(this.loadingService.lockUIUntilComplete())
      .subscribe({
        next: () => {
          const successMessage = this.uri ? `Device at ${this.uri} restarted` : 'Device restarted';
          this.toastr.success(successMessage);
        },
        error: (err: HttpErrorResponse) => {
          const errorMessage = this.uri ? `Failed to restart device at ${this.uri}. ${err.message}` : `Failed to restart device. ${err.message}`;
          this.toastr.error(errorMessage);
        }
      });
  }

  get dropdownFrequency(): Dropdown {
    return this.buildDropdown('frequency', this.frequencyOptions, this.defaultFrequency);
  }

  get dropdownVoltage(): Dropdown {
    return this.buildDropdown('coreVoltage', this.voltageOptions, this.defaultVoltage);
  }

  get dropdownTuningMaxVoltage(): Dropdown {
    return this.buildDropdown('vtMaxVoltageMv', this.voltageOptions, this.defaultVoltage);
  }

  get dropdownTuningMinVoltage(): Dropdown {
    const defaultValue = 1000;
    const options = [...new Set([...this.voltageOptions, defaultValue])].sort((a, b) => a - b);
    return this.buildDropdown('vtMinVoltageMv', options, defaultValue);
  }

  get coreVoltageLabel(): string {
    return this.form?.get('voltageTuningEnabled')?.value === false ? 'Core Voltage' : 'Max Core Voltage';
  }

  get coreVoltageTooltip(): string {
    return this.form?.get('voltageTuningEnabled')?.value === false
      ? 'Configured core voltage used when automatic voltage tuning is disabled.'
      : 'Maximum configured core voltage allowed while optimizing hashrate per watt.';
  }

  get displayTimeoutMaxSteps(): number {
    return DISPLAY_TIMEOUT_STEPS.length - 1;
  }

  get displayTimeoutMaxValue(): number {
    return DISPLAY_TIMEOUT_STEPS[this.displayTimeoutMaxSteps - 1];
  }

  get statsFrequencyMaxSteps(): number {
    return STATS_FREQUENCY_STEPS.length - 1;
  }

  get statsFrequencyMaxValue(): number {
    return STATS_FREQUENCY_STEPS[this.statsFrequencyMaxSteps];
  }

  buildDropdown(formField: string, apiOptions: number[], defaultValue: number): Dropdown {
    if (!apiOptions.length) {
      return [];
    }

    // Convert options from API to dropdown format
    const options = apiOptions.map(option => {
      return {
        name: defaultValue === option ? `${option} (Default)` : `${option}`,
        value: option
      };
    });

    // Get current field value from form
    const currentValue = this.form?.get(formField)?.value;

    // If current field value exists and isn't in the options
    if (currentValue && !options.some(opt => opt.value === currentValue)) {
      options.push({
        name: `${currentValue} (Custom)`,
        value: currentValue
      });
      // Sort options by value
      options.sort((a, b) => a.value - b.value);
    }

    return options;
  }

  get noRestartFields(): string[] {
    return [
      'displayTimeout',
      'coreVoltage',
      'voltageTuningEnabled',
      'vtSearchDirection',
      'vtMinVoltageMv',
      'vtMaxVoltageMv',
      'vtTargetTemp',
      'frequency',
      'autofanspeed',
      ...(this.liveMinimumFanSpeed ? ['minfanspeed'] : []),
      'manualFanSpeed',
      'temptarget',
      'overheat_mode',
      'statsFrequency'
    ];
  }

  get tuningControlsFan(): boolean {
    return this.voltageTuningForcesAutoFan && this.form?.get('voltageTuningEnabled')?.value === true;
  }

  get isRestartRequired(): boolean {
    return Object.entries(this.form.controls)
      .some(([field, control]) => control.dirty && !this.noRestartFields.includes(field) &&
        (!this.tuningControlsFan || !FAN_SETTINGS.includes(field)));
  }
}
