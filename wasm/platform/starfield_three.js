(function(global) {
  'use strict';

  // Shared shader-based starfield used by the launch splash and stream transition.
  // Time and speed are supplied by each caller so this module owns no animation loop.
  function getSharedPixelRatio() {
    return global.MoonlightUiRenderResolution
      ? global.MoonlightUiRenderResolution.getPixelRatio() : 1;
  }

  function create(canvas, options) {
    if (!global.THREE || !canvas) {
      throw new Error('Three.js r134 or a target canvas is unavailable.');
    }

    options = options || {};

    var THREE = global.THREE;
    var count = options.count || 4000;
    var spread = options.spread || 50;
    var pointSize = options.pointSize || 0.15;
    var farBrightness = options.farBrightness == null ? 0.5 : options.farBrightness;
    var fov = options.fov || 75;
    var background = options.background == null ? 0x000007 : options.background;
    var width = Math.max(1, options.width || canvas.clientWidth || global.innerWidth || 960);
    var height = Math.max(1, options.height || canvas.clientHeight || global.innerHeight || 540);
    var pixelRatio = getSharedPixelRatio();
    var disposed = false;
    var speed = 0;

    var scene = new THREE.Scene();
    scene.background = new THREE.Color(background);

    var camera = new THREE.PerspectiveCamera(fov, width / height, 0.1, 1000);
    camera.position.z = 5;

    // Optionally place the starfield's vanishing point at a pixel coordinate
    // within the supplied canvas. Other callers retain the viewport center.
    var centerX = options.centerX == null ? width / 2 : options.centerX;
    var centerY = options.centerY == null ? height / 2 : options.centerY;
    var centerOffsetScale = 2 * camera.position.z *
      Math.tan(THREE.MathUtils.degToRad(fov * 0.5)) / height;
    camera.lookAt(
      -(centerX - width / 2) * centerOffsetScale,
      (centerY - height / 2) * centerOffsetScale,
      0
    );

    var renderer = new THREE.WebGLRenderer({
      canvas: canvas,
      alpha: true,
      antialias: options.antialias === true,
      powerPreference: 'high-performance'
    });
    renderer.setPixelRatio(pixelRatio);
    renderer.setSize(width, height, false);

    // One radial sprite texture is shared by all points.
    var spriteCanvas = document.createElement('canvas');
    var spriteSize = Math.max(1, Math.round(64 * pixelRatio));
    var spriteCenter = spriteSize / 2;
    spriteCanvas.width = spriteCanvas.height = spriteSize;
    var spriteContext = spriteCanvas.getContext('2d');
    var gradient = spriteContext.createRadialGradient(
      spriteCenter, spriteCenter, 0, spriteCenter, spriteCenter, spriteCenter);
    gradient.addColorStop(0, 'rgba(255,255,255,1)');
    gradient.addColorStop(0.25, 'rgba(220,235,255,0.8)');
    gradient.addColorStop(1, 'rgba(160,190,255,0)');
    spriteContext.fillStyle = gradient;
    spriteContext.fillRect(0, 0, spriteSize, spriteSize);

    var starTexture = new THREE.CanvasTexture(spriteCanvas);
    starTexture.minFilter = THREE.LinearFilter;
    starTexture.generateMipmaps = false;

    // Position is static; travel, per-star speed and phase are shader inputs.
    var geometry = new THREE.BufferGeometry();
    var positions = new Float32Array(count * 3);
    var speedFactors = new Float32Array(count);
    var phases = new Float32Array(count);

    for (var i = 0; i < count; i++) {
      var offset = i * 3;
      positions[offset] = (Math.random() - 0.5) * spread;
      positions[offset + 1] = (Math.random() - 0.5) * spread;
      positions[offset + 2] = -5;
      speedFactors[i] = 0.5 + Math.random() * 1.5;
      phases[i] = Math.random() * spread;
    }

    geometry.setAttribute('position', new THREE.BufferAttribute(positions, 3));
    geometry.setAttribute('aSpeedFactor', new THREE.BufferAttribute(speedFactors, 1));
    geometry.setAttribute('aPhase', new THREE.BufferAttribute(phases, 1));

    var uniforms = {
      uTravel: { value: 0 },
      uSpread: { value: spread },
      uMap: { value: starTexture },
      uColor: { value: new THREE.Color(0xffffff) },
      uSize: { value: pointSize },
      uFarBrightness: { value: farBrightness },
      uPixelRatio: { value: pixelRatio },
      uScale: {
        value: height / (2 * Math.tan(THREE.MathUtils.degToRad(fov * 0.5)))
      }
    };

    var material = new THREE.ShaderMaterial({
      uniforms: uniforms,
      transparent: true,
      depthWrite: false,
      blending: THREE.AdditiveBlending,
      vertexShader: [
        'attribute float aSpeedFactor;',
        'attribute float aPhase;',
        'uniform float uTravel;',
        'uniform float uSpread;',
        'uniform float uSize;',
        'uniform float uFarBrightness;',
        'uniform float uPixelRatio;',
        'uniform float uScale;',
        'varying float vBrightness;',
        'void main() {',
        '  float rawOffset = mod(uTravel * aSpeedFactor + aPhase, uSpread + 3.0);',
        '  vec3 pos = vec3(position.xy, -(uSpread + 5.0) + rawOffset);',
        '  vec4 mvPosition = modelViewMatrix * vec4(pos, 1.0);',
        '  gl_Position = projectionMatrix * mvPosition;',
        '  float dist = max(-mvPosition.z, 0.0001);',
        '  gl_PointSize = clamp(uSize * uScale * uPixelRatio / dist, 1.0, 128.0);',
        '  float normDist = clamp(dist / (uSpread + 5.0), 0.0, 1.0);',
        '  vBrightness = mix(1.0, uFarBrightness, pow(normDist, 1.2));',
        '}'
      ].join('\n'),
      fragmentShader: [
        'uniform sampler2D uMap;',
        'uniform vec3 uColor;',
        'varying float vBrightness;',
        'void main() {',
        '  vec4 texel = texture2D(uMap, gl_PointCoord);',
        '  if (texel.a < 0.01) discard;',
        '  vec3 col = uColor * texel.rgb * vBrightness;',
        '  float alpha = clamp(texel.a * vBrightness, 0.0, 1.0);',
        '  gl_FragColor = vec4(col, alpha);',
        '}'
      ].join('\n')
    });

    var points = new THREE.Points(geometry, material);
    points.frustumCulled = false;
    scene.add(points);

    function resize(nextWidth, nextHeight) {
      if (disposed) return;

      width = Math.max(1, nextWidth || canvas.clientWidth || global.innerWidth || 1);
      height = Math.max(1, nextHeight || canvas.clientHeight || global.innerHeight || 1);
      pixelRatio = getSharedPixelRatio();

      camera.aspect = width / height;
      camera.updateProjectionMatrix();
      renderer.setPixelRatio(pixelRatio);
      renderer.setSize(width, height, false);

      uniforms.uPixelRatio.value = pixelRatio;
      uniforms.uScale.value = height /
        (2 * Math.tan(THREE.MathUtils.degToRad(camera.fov * 0.5)));
    }

    return {
      setSpeed: function(value) {
        speed = Number.isFinite(value) ? value : 0;
      },

      update: function(deltaSeconds) {
        if (disposed || !Number.isFinite(deltaSeconds) || deltaSeconds <= 0) return;
        uniforms.uTravel.value += speed * deltaSeconds;
      },

      render: function() {
        if (!disposed) renderer.render(scene, camera);
      },

      // Render a caller-owned overlay in the same WebGL context and frame.
      renderWithOverlay: function(overlayScene, overlayCamera) {
        if (disposed || !overlayScene || !overlayCamera) return;
        var previousAutoClear = renderer.autoClear;
        renderer.autoClear = false;
        renderer.setClearColor(background, 1);
        renderer.clear(true, true, true);
        renderer.render(scene, camera);
        renderer.render(overlayScene, overlayCamera);
        renderer.autoClear = previousAutoClear;
      },

      resize: resize,

      clear: function(alpha) {
        if (disposed) return;
        points.visible = false;
        scene.background = null;
        renderer.setClearColor(background, alpha == null ? 0 : alpha);
        renderer.clear(true, true, true);
      },

      dispose: function() {
        if (disposed) return;
        disposed = true;
        scene.remove(points);
        geometry.dispose();
        material.dispose();
        starTexture.dispose();

        try {
          renderer.dispose();
          if (typeof renderer.forceContextLoss === 'function') renderer.forceContextLoss();
        } catch (error) {
          console.warn('[starfield_three.js] Could not fully release the Three.js renderer:', error);
        }
      }
    };
  }

  global.ThreeStarfield = { create: create };
})(window);
