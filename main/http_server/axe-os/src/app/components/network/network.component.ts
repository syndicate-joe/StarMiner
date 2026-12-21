import { Component, ViewChild, AfterViewInit } from '@angular/core';
import { FormGroup } from '@angular/forms';
import { Router } from '@angular/router';
import { Observable } from 'rxjs';
import { NetworkEditComponent } from '../network-edit/network.edit.component';

@Component({
  selector: 'app-network',
  templateUrl: './network.component.html',
  styleUrls: ['./network.component.scss'],
})
export class NetworkComponent implements AfterViewInit {
  form$!: Observable<FormGroup | null>;

  @ViewChild(NetworkEditComponent) networkEditComponent!: NetworkEditComponent;

  constructor(private router: Router) {}

  ngAfterViewInit() {
    this.form$ = this.networkEditComponent.form$;
  }

  get isApNetwork(): boolean {
    return this.router.url.startsWith('/ap/network');
  }
}
