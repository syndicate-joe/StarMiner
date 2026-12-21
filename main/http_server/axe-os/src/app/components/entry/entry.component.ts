import { Component, OnInit } from '@angular/core';
import { Router } from '@angular/router';
import { catchError, first, of, retry, timer } from 'rxjs';

import { SystemService } from '../../services/system.service';

@Component({
  selector: 'app-entry',
  templateUrl: './entry.component.html'
})
export class EntryComponent implements OnInit {
  constructor(
    private router: Router,
    private systemService: SystemService
  ) { }

  ngOnInit(): void {
    this.systemService.getBindingStatus().pipe(
      retry({ count: 2, delay: () => timer(300) }),
      first(),
      catchError(() => of(null))
    ).subscribe((info) => {
      this.router.navigate([info?.bindUser ? '/dashboard' : '/home'], { replaceUrl: true });
    });
  }
}
