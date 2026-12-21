import { Component, ElementRef, HostListener, ViewChild } from '@angular/core';
import { Observable, switchMap, shareReplay, timer, distinctUntilChanged, finalize } from 'rxjs';
import { HttpErrorResponse, HttpEventType } from '@angular/common/http';
import { ToastrService } from 'ngx-toastr';
import { LoadingService } from 'src/app/services/loading.service';
import { SystemService } from 'src/app/services/system.service';
import { ModalComponent } from '../modal/modal.component';

type UpgradeTarget = 'firmware' | 'website';

@Component({
  selector: 'app-update',
  templateUrl: './update.component.html',
  styleUrls: ['./update.component.scss']
})
export class UpdateComponent {

  public firmwareUpdateProgress: number | null = null;
  public websiteUpdateProgress: number | null = null;

  public info$: Observable<any>;

  public pendingUpgradeType: UpgradeTarget | null = null;
  public pendingUpgradeFile: File | null = null;
  public upgradeInProgress = false;
  public readonly upgradesDisabled = true;

  @ViewChild('firmwareInput') firmwareInput!: ElementRef<HTMLInputElement>;
  @ViewChild('websiteInput') websiteInput!: ElementRef<HTMLInputElement>;

  @ViewChild('compatibilityModal') compatibilityModal!: ModalComponent;
  @ViewChild('confirmUpgradeModal') confirmUpgradeModal!: ModalComponent;

  constructor(
    private systemService: SystemService,
    private toastrService: ToastrService,
    private loadingService: LoadingService,
  ) {
    this.info$ = timer(0, 5000).pipe(
      switchMap(() => this.systemService.getInfo()),
      distinctUntilChanged((prev, curr) => JSON.stringify(prev) === JSON.stringify(curr)),
      shareReplay({ refCount: true, bufferSize: 1 })
    );
  }

  private otaUpdate(file: File) {
    this.upgradeInProgress = true;
    this.systemService.performOTAUpdate(file)
      .pipe(
        this.loadingService.lockUIUntilComplete(),
        finalize(() => {
          this.firmwareUpdateProgress = null;
          this.upgradeInProgress = false;
        })
      )
      .subscribe({
        next: (event) => {
          if (event.type === HttpEventType.UploadProgress) {
            this.firmwareUpdateProgress = Math.round((event.loaded / (event.total as number)) * 100);
          } else if (event.type === HttpEventType.Response) {
            if (event.ok) {
              this.toastrService.success('Firmware updated. Device has been successfully restarted.');

            } else {
              this.toastrService.error(event.statusText);
            }
          }
          else if (event instanceof HttpErrorResponse)
          {
            this.toastrService.error(event.error);
          }
        },
        error: (err) => {
          this.toastrService.error(err.error);
        }
      });
  }

  private otaWWWUpdate(file: File) {
    this.upgradeInProgress = true;
    this.systemService.performWWWOTAUpdate(file)
      .pipe(
        this.loadingService.lockUIUntilComplete(),
        finalize(() => {
          this.websiteUpdateProgress = null;
          this.upgradeInProgress = false;
        })
      ).subscribe({
        next: (event) => {
          if (event.type === HttpEventType.UploadProgress) {
            this.websiteUpdateProgress = Math.round((event.loaded / (event.total as number)) * 100);
          } else if (event.type === HttpEventType.Response) {
            if (event.ok) {
              this.toastrService.success('AxeOS updated. The page will reload in a few seconds.');
              setTimeout(() => {
                window.location.reload();
              }, 2000);
            } else {
              this.toastrService.error(event.statusText);
            }
          }
          else if (event instanceof HttpErrorResponse)
          {
            const errorMessage = event.error?.message || event.message || 'Unknown error occurred';
            this.toastrService.error(errorMessage);
          }
        },
        error: (err) => {
          const errorMessage = err.error?.message || err.message || 'Unknown error occurred';
          this.toastrService.error(errorMessage);
        }
      });
  }

  public requestBrowse(type: UpgradeTarget): void {
    if (this.upgradesDisabled || this.upgradeInProgress) {
      return;
    }

    this.pendingUpgradeType = type;
    this.pendingUpgradeFile = null;
    this.compatibilityModal.isVisible = true;
  }

  public confirmBrowse(): void {
    if (this.upgradesDisabled || this.upgradeInProgress) {
      return;
    }

    const type = this.pendingUpgradeType;
    this.compatibilityModal.isVisible = false;

    if (type === 'firmware') {
      this.firmwareInput.nativeElement.click();
      return;
    }

    if (type === 'website') {
      this.websiteInput.nativeElement.click();
    }
  }

  public cancelCompatibilityNotice(): void {
    this.pendingUpgradeType = null;
    this.pendingUpgradeFile = null;
    this.compatibilityModal.isVisible = false;
  }

  public onFileSelected(type: UpgradeTarget, event: Event): void {
    if (this.upgradesDisabled || this.upgradeInProgress) {
      return;
    }

    const input = event.target as HTMLInputElement;
    const file = input.files && input.files.length > 0 ? input.files[0] : null;
    input.value = '';

    if (!file) {
      this.pendingUpgradeType = null;
      return;
    }

    const expectedName = type === 'firmware' ? 'esp-miner.bin' : 'www.bin';
    if (file.name != expectedName) {
      this.toastrService.error(`Incorrect file, looking for ${expectedName}.`);
      this.pendingUpgradeType = null;
      return;
    }

    this.pendingUpgradeType = type;
    this.pendingUpgradeFile = file;
    this.confirmUpgradeModal.isVisible = true;
  }

  public confirmUpgrade(): void {
    if (this.upgradesDisabled || this.upgradeInProgress) {
      return;
    }

    const type = this.pendingUpgradeType;
    const file = this.pendingUpgradeFile;

    this.confirmUpgradeModal.isVisible = false;
    this.pendingUpgradeType = null;
    this.pendingUpgradeFile = null;

    if (!type || !file) {
      return;
    }

    if (type === 'firmware') {
      this.otaUpdate(file);
    } else {
      this.otaWWWUpdate(file);
    }
  }

  public cancelUpgrade(): void {
    this.pendingUpgradeType = null;
    this.pendingUpgradeFile = null;
    this.confirmUpgradeModal.isVisible = false;
  }

  @HostListener('window:beforeunload', ['$event'])
  public preventRefreshDuringUpgrade(event: BeforeUnloadEvent): void {
    if (!this.upgradeInProgress) {
      return;
    }

    event.preventDefault();
    event.returnValue = '';
  }
}
