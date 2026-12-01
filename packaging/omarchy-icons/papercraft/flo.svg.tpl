<svg xmlns="http://www.w3.org/2000/svg" width="512" height="512" viewBox="0 0 512 512">
  <!-- flo-icon: placed here by Flo, which keeps it up to date. Delete this line to keep a drawing of your own. -->
  <title>Flo</title>
  <desc>Flo's folder seen from the front: a back with its tab and a front panel with a flowing line across it, each with a hard shadow, on a transparent background.</desc>
  <defs>
    <linearGradient id="front" x1="0" y1="0" x2="1" y2="1">
      <stop stop-color="{{ icon_main }}"/>
      <stop offset="1" stop-color="{{ icon_main_end }}"/>
    </linearGradient>
  </defs>
  <g transform="translate(256 256) scale(1.2) translate(-256 -260)">
  <!-- Back of the folder with its tab. -->
  <path d="M84 118Q84 98 104 98H196Q206 98 212 106L226 126H408Q428 126 428 146V392Q428 412 408 412H104Q84 412 84 392Z" fill="{{ icon_shadow }}" transform="translate(0 8)"/>
  <path d="M84 118Q84 98 104 98H196Q206 98 212 106L226 126H408Q428 126 428 146V392Q428 412 408 412H104Q84 412 84 392Z" fill="{{ icon_mark }}"/>
  <!-- Front of the folder. -->
  <rect x="84" y="196" width="344" height="226" rx="20" fill="{{ icon_shadow }}" transform="translate(0 8)"/>
  <rect x="84" y="196" width="344" height="226" rx="20" fill="url(#front)"/>
  <!-- The flow line, Flo's mark. -->
  <path d="M140 326c43.5-43.5 72.5 29 116-14.5s72.5 29 116-14.5" fill="none" stroke="{{ icon_shadow }}" stroke-width="28" stroke-linecap="round" transform="translate(0 7)"/>
  <path d="M140 326c43.5-43.5 72.5 29 116-14.5s72.5 29 116-14.5" fill="none" stroke="{{ icon_paper }}" stroke-width="28" stroke-linecap="round"/>
  </g>
</svg>
