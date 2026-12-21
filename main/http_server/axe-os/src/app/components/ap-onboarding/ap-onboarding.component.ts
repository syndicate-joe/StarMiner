import { DOCUMENT } from '@angular/common';
import { Component, Inject, OnDestroy, OnInit } from '@angular/core';
import { Router } from '@angular/router';

@Component({
  selector: 'app-ap-onboarding',
  templateUrl: './ap-onboarding.component.html',
  styleUrls: ['./ap-onboarding.component.scss']
})
export class ApOnboardingComponent implements OnInit, OnDestroy {
  currentStep = 0;
  readonly enterHomeDelaySeconds = 5;
  enterHomeRemainingSeconds = this.enterHomeDelaySeconds;
  enterHomeReady = false;
  private previousBodyStyles = {
    overflow: '',
    overscrollBehavior: '',
    position: '',
    top: '',
    left: '',
    right: '',
    width: '',
  };
  private lockedScrollY = 0;
  private enterHomeCountdownId: ReturnType<typeof setInterval> | null = null;

  constructor(
    @Inject(DOCUMENT) private document: Document,
    private router: Router,
  ) {}

  ngOnInit(): void {
    const body = this.document.body;
    const win = this.document.defaultView;

    this.lockedScrollY = win?.scrollY ?? 0;
    this.previousBodyStyles = {
      overflow: body.style.overflow,
      overscrollBehavior: body.style.overscrollBehavior,
      position: body.style.position,
      top: body.style.top,
      left: body.style.left,
      right: body.style.right,
      width: body.style.width,
    };

    body.style.overflow = 'hidden';
    body.style.overscrollBehavior = 'none';
    body.style.position = 'fixed';
    body.style.top = `-${this.lockedScrollY}px`;
    body.style.left = '0';
    body.style.right = '0';
    body.style.width = '100%';
  }

  ngOnDestroy(): void {
    const body = this.document.body;
    const win = this.document.defaultView;

    this.clearEnterHomeCountdown();

    body.style.overflow = this.previousBodyStyles.overflow;
    body.style.overscrollBehavior = this.previousBodyStyles.overscrollBehavior;
    body.style.position = this.previousBodyStyles.position;
    body.style.top = this.previousBodyStyles.top;
    body.style.left = this.previousBodyStyles.left;
    body.style.right = this.previousBodyStyles.right;
    body.style.width = this.previousBodyStyles.width;

    win?.scrollTo(0, this.lockedScrollY);
  }

  previousStep(): void {
    if (this.currentStep === 0) {
      this.router.navigate(['/ap/network']);
      return;
    }

    this.currentStep--;
    this.resetEnterHomeCountdown();
  }

  nextStep(): void {
    if (this.currentStep >= 1) {
      if (!this.enterHomeReady) {
        return;
      }

      this.goHome();
      return;
    }

    this.currentStep++;
    this.startEnterHomeCountdown();
  }

  goHome(): void {
    this.clearEnterHomeCountdown();
    this.router.navigate(['/home']);
  }

  get enterHomeButtonLabel(): string {
    if (this.currentStep !== 1) {
      return 'Next';
    }

    if (this.enterHomeReady) {
      return 'Enter home';
    }

    return `Enter home (${this.enterHomeRemainingSeconds}s)`;
  }

  private startEnterHomeCountdown(): void {
    this.clearEnterHomeCountdown();
    this.enterHomeRemainingSeconds = this.enterHomeDelaySeconds;
    this.enterHomeReady = false;

    this.enterHomeCountdownId = setInterval(() => {
      this.enterHomeRemainingSeconds = Math.max(0, this.enterHomeRemainingSeconds - 1);

      if (this.enterHomeRemainingSeconds === 0) {
        this.enterHomeReady = true;
        this.clearEnterHomeCountdown();
      }
    }, 1000);
  }

  private resetEnterHomeCountdown(): void {
    this.clearEnterHomeCountdown();
    this.enterHomeRemainingSeconds = this.enterHomeDelaySeconds;
    this.enterHomeReady = false;
  }

  private clearEnterHomeCountdown(): void {
    if (this.enterHomeCountdownId === null) {
      return;
    }

    clearInterval(this.enterHomeCountdownId);
    this.enterHomeCountdownId = null;
  }
}
