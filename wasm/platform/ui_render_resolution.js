(function(global) {
  'use strict';

  var BASE_WIDTH = 1920;
  var BASE_HEIGHT = 1080;
  var PROFILES = {
    '1280:720': { width: 1280, height: 720 },
    '1920:1080': { width: 1920, height: 1080 },
    '2560:1440': { width: 2560, height: 1440 },
    '3840:2160': { width: 3840, height: 2160 }
  };

  function readProfileKey() {
    try {
      var saved = global.localStorage.getItem('moonlight.uiViewport');
      if (Object.prototype.hasOwnProperty.call(PROFILES, saved)) return saved;
    } catch (error) {
      console.warn('[ui_render_resolution.js] Could not read the UI rendering profile; using 1920x1080:', error);
    }
    return '1920:1080';
  }

  var profileKey = readProfileKey();
  var profile = PROFILES[profileKey];
  var scale = profile.width / BASE_WIDTH;

  function getViewportSize() {
    var root = global.document && global.document.documentElement;
    return {
      width: Math.max(1, global.innerWidth || (root && root.clientWidth) || BASE_WIDTH),
      height: Math.max(1, global.innerHeight || (root && root.clientHeight) || BASE_HEIGHT)
    };
  }

  function getSize(target) {
    var viewport = getViewportSize();
    var bounds = target && typeof target.getBoundingClientRect === 'function'
      ? target.getBoundingClientRect() : null;
    var widthFraction = bounds && bounds.width > 0
      ? bounds.width / viewport.width : 1;
    var heightFraction = bounds && bounds.height > 0
      ? bounds.height / viewport.height : 1;

    return {
      width: Math.max(1, Math.round(profile.width * widthFraction)),
      height: Math.max(1, Math.round(profile.height * heightFraction)),
      profile: profileKey,
      scale: scale
    };
  }

  global.MoonlightUiRenderResolution = {
    baseWidth: BASE_WIDTH,
    baseHeight: BASE_HEIGHT,
    getProfile: function() {
      return {
        key: profileKey,
        width: profile.width,
        height: profile.height,
        scale: scale
      };
    },
    getScale: function() {
      return scale;
    },
    getPixelRatio: function() {
      return scale;
    },
    getSize: getSize
  };

  console.info(
    '[ui-render-resolution] profile=' + profileKey +
    ' base=' + BASE_WIDTH + 'x' + BASE_HEIGHT +
    ' scale=' + scale
  );
})(window);
